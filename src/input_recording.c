#include "input_recording.h"
#include "json_reader.h"
#include "json_writer.h"
#include "runner.h"
#include "runner_mouse_mapping.h"

#include "utils.h"

#include "stdio_compat.h"
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include "string_compat.h"

#include "stb_ds.h"

#ifdef _WIN32
#include <process.h>
#define bsGetProcessId() ((int) _getpid())
#else
#include <unistd.h>
#define bsGetProcessId() ((int) getpid())
#endif

// ===[ InputFrame helpers ]===

static void InputFrame_destroy(InputFrame* frame) {
    if (frame == nullptr) return;
    arrfree(frame->keysPressed);
    arrfree(frame->keysReleased);
    arrfree(frame->gamepadMetadata);
    frame->keysPressed = nullptr;
    frame->keysReleased = nullptr;
    frame->gamepadMetadata = nullptr;
}

// Ownership-fused destroy for recordedFrames-ownership sites. The accounting
// decrement is inseparable from the destroy execution: both live behind one
// call, so a statement-deletion mutation at an ownership site cannot keep the
// decrement while skipping the destroy - deleting this call removes both and
// the outstanding count necessarily stays positive. Domain discipline: ONLY
// recordedFrames ownership destruction uses this wrapper; playback arrays and
// segment-parse temporaries are different ownership domains and are not
// counted.
static void InputRecording_destroyOwnedFrame(InputRecording* recording, InputFrame* frame) {
    InputFrame_destroy(frame);
    recording->leakCheckOutstandingFrames -= 1;
}

static InputFrame InputFrame_capture(const Runner* runner, bool filterDebugKeys, bool filterSaveStateKeys, const InputFrame* previousFrame, bool recordingStart) {
    InputFrame frame = {0};
    if (runner == nullptr) return frame;

    RunnerKeyboardState* kb = runner->keyboard;
    if (kb != nullptr) {
        repeat(GML_KEY_COUNT, key) {
            if (filterDebugKeys && (key == 'P' || key == 'O')) continue;
            if (filterSaveStateKeys && (key == VK_F9 || key == VK_F10 || key == VK_F11)) continue;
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
        // Room coordinates are part of the recorded input state. Compute them
        // synchronously from the live screen/view/camera state rather than
        // copying mouse->roomX/Y, which is only an observational cache and may
        // still describe the previous render/room on this frame.
        GMLReal capturedRoomX = (GMLReal) mouse->roomX;
        GMLReal capturedRoomY = (GMLReal) mouse->roomY;
        RunnerMouseMapping_computeRoomPosition(runner, mouse, &capturedRoomX, &capturedRoomY);
        frame.mouseX = capturedRoomX;
        frame.mouseY = capturedRoomY;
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

            // Internal buttons 6/7 are the analog LT/RT triggers. Preserve
            // their analog precision; all other buttonValues are digital.
            frame.gamepadTriggerValues[slotIndex][0] = slot->buttonValue[6];
            frame.gamepadTriggerValues[slotIndex][1] = slot->buttonValue[7];

            // Device identity is immutable for one physical connection. Record
            // it only on the rising edge of slot connectivity; continuous
            // frames stay compact and playback retains the identity until
            // disconnect. Container recording derives the edge from the prior
            // recorded frame; standalone frame capture falls back to connectedPrev.
            bool previousConnected = previousFrame != nullptr
                && (previousFrame->gamepadConnectedMask & ((uint32_t) 1u << slotIndex)) != 0;
            bool connectionStart = slot->connected && (recordingStart
                || (previousFrame != nullptr ? !previousConnected : !slot->connectedPrev));
            if (connectionStart) {
                InputGamepadMetadata metadata = {0};
                metadata.slot = (int32_t) slotIndex;
                memcpy(metadata.description, slot->description, sizeof(metadata.description));
                memcpy(metadata.guid, slot->guid, sizeof(metadata.guid));
                arrput(frame.gamepadMetadata, metadata);
            }
        }
    }

    return frame;
}

static void InputFrame_applyMouse(const InputFrame* frame, Runner* runner) {
    if (frame == nullptr || runner == nullptr) return;
    RunnerMouseState* mouse = runner->mouse;
    if (mouse == nullptr || !frame->hasMouse) return;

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

static void InputFrame_apply(const InputFrame* frame, Runner* runner, bool filterSaveStateKeys) {
    if (frame == nullptr || runner == nullptr) return;

    RunnerKeyboardState* kb = runner->keyboard;
    if (kb != nullptr) {
        repeat(arrlen(frame->keysPressed), i) {
            int32_t key = frame->keysPressed[i];
            // F9-F11 are engine-meta save-state controls. A playback frame is
            // recorded provenance, never a live user request; even a legacy or
            // hand-edited artifact must not be able to trigger nested restores.
            if (filterSaveStateKeys && (key == VK_F9 || key == VK_F10 || key == VK_F11)) continue;
            RunnerKeyboard_onKeyDown(kb, key);
        }
        repeat(arrlen(frame->keysReleased), i) {
            int32_t key = frame->keysReleased[i];
            if (filterSaveStateKeys && (key == VK_F9 || key == VK_F10 || key == VK_F11)) continue;
            RunnerKeyboard_onKeyUp(kb, key);
        }
    }

    InputFrame_applyMouse(frame, runner);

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
            slot->connectedPrev = slot->connected;
            slot->connected = connected;
            slot->jid = (int) slotIndex;

            repeat(GP_BUTTON_COUNT, button) {
                bool down = connected && (buttonMask & ((uint32_t) 1u << button)) != 0;
                slot->buttonDown[button] = down;
                slot->buttonPressed[button] = down && !previousDown[button];
                slot->buttonReleased[button] = !down && previousDown[button];
                if (button == 6) {
                    slot->buttonValue[button] = frame->gamepadTriggerValues[slotIndex][0];
                } else if (button == 7) {
                    slot->buttonValue[button] = frame->gamepadTriggerValues[slotIndex][1];
                } else {
                    slot->buttonValue[button] = down ? 1.0f : 0.0f;
                }
            }

            repeat(GP_AXIS_COUNT, axis) {
                slot->axisValue[axis] = frame->gamepadAxisValues[slotIndex][axis];
            }

            bool metadataFound = false;
            repeat(arrlen(frame->gamepadMetadata), metadataIndex) {
                const InputGamepadMetadata* metadata = &frame->gamepadMetadata[metadataIndex];
                if (metadata->slot != (int32_t) slotIndex) continue;
                snprintf(slot->description, sizeof(slot->description), "%s", metadata->description);
                snprintf(slot->guid, sizeof(slot->guid), "%s", metadata->guid);
                metadataFound = true;
                break;
            }
            // Metadata is connection-scoped. Keep it while the connection
            // persists; clear it when the slot is disconnected. A standalone
            // frame stream that starts mid-connection has no earlier metadata
            // frame to inherit from, so a missing first-connection entry is
            // empty there; dense container validation rejects such logs.
            if (!connected || (!metadataFound && !slot->connectedPrev)) {
                slot->description[0] = '\0';
                slot->guid[0] = '\0';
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

        // Slot-major analog trigger values: slot * 2 + trigger (LT, RT).
        JsonWriter_key(writer, "triggerValues");
        JsonWriter_beginArray(writer);
        repeat(MAX_GAMEPADS, slotIndex) {
            JsonWriter_double(writer, (double) frame->gamepadTriggerValues[slotIndex][0]);
            JsonWriter_double(writer, (double) frame->gamepadTriggerValues[slotIndex][1]);
        }
        JsonWriter_endArray(writer);

        // Sparse connection-scoped device identity. Keys are canonical slot
        // numbers and appear only on a slot connectivity rising edge.
        JsonWriter_key(writer, "metadata");
        JsonWriter_beginObject(writer);
        repeat(arrlen(frame->gamepadMetadata), metadataIndex) {
            const InputGamepadMetadata* metadata = &frame->gamepadMetadata[metadataIndex];
            char slotKey[8];
            snprintf(slotKey, sizeof(slotKey), "%d", (int) metadata->slot);
            JsonWriter_key(writer, slotKey);
            JsonWriter_beginObject(writer);
            JsonWriter_propertyString(writer, "description", metadata->description);
            JsonWriter_propertyString(writer, "guid", metadata->guid);
            JsonWriter_endObject(writer);
        }
        JsonWriter_endObject(writer);

        JsonWriter_endObject(writer);
    }

    JsonWriter_endObject(writer);
}

// ===[ Strict v2 schema validation ]===

static bool schemaFail(const char* field, const char* problem) {
    logError("InputRecording: invalid v2 input frame schema at %s: %s\n", field, problem);
    return false;
}

static bool validateObjectKeys(JsonValue* object, const char* const* allowedKeys, int allowedCount, const char* objectName) {
    int count = JsonReader_objectLength(object);
    repeat(count, i) {
        const char* key = JsonReader_getJsonKeyByIndex(object, (int) i);
        bool allowed = false;
        repeat(allowedCount, allowedIndex) {
            if (strcmp(key, allowedKeys[allowedIndex]) == 0) {
                allowed = true;
                break;
            }
        }
        if (!allowed) return schemaFail(objectName, "unknown object key");

        repeat(i, prior) {
            if (strcmp(key, JsonReader_getJsonKeyByIndex(object, (int) prior)) == 0) {
                return schemaFail(objectName, "duplicate object key");
            }
        }
    }
    return true;
}

static JsonValue* requiredField(JsonValue* object, const char* key, const char* objectName) {
    JsonValue* value = JsonReader_getJsonValueByKey(object, key);
    if (value == nullptr) {
        schemaFail(objectName, "missing required field");
        return nullptr;
    }
    return value;
}

static bool strictNumberField(JsonValue* object, const char* key, const char* objectName, double* out) {
    JsonValue* value = requiredField(object, key, objectName);
    if (value == nullptr) return false;
    if (!JsonReader_isNumber(value) || !isfinite(JsonReader_getDouble(value))) {
        return schemaFail(key, "expected finite number");
    }
    *out = JsonReader_getDouble(value);
    return true;
}

static bool strictIntegerField(JsonValue* object, const char* key, const char* objectName, int64_t min, int64_t max, int64_t* out) {
    double number = 0.0;
    if (!strictNumberField(object, key, objectName, &number)) return false;
    if (number < (double) min || number > (double) max || (double) (int64_t) number != number) {
        return schemaFail(key, "expected integer in range");
    }
    *out = (int64_t) number;
    return true;
}

static bool strictBoolField(JsonValue* object, const char* key, const char* objectName, bool* out) {
    JsonValue* value = requiredField(object, key, objectName);
    if (value == nullptr) return false;
    if (!JsonReader_isBool(value)) return schemaFail(key, "expected boolean");
    *out = JsonReader_getBool(value);
    return true;
}

static bool strictStringField(JsonValue* object, const char* key, const char* objectName, size_t maxLength, const char** out) {
    JsonValue* value = requiredField(object, key, objectName);
    if (value == nullptr) return false;
    if (!JsonReader_isString(value)) return schemaFail(key, "expected string");
    const char* string = JsonReader_getString(value);
    if (strlen(string) > maxLength) return schemaFail(key, "string too long");
    *out = string;
    return true;
}

static bool strictArrayField(JsonValue* object, const char* key, const char* objectName, int expectedLength, JsonValue** out) {
    JsonValue* value = requiredField(object, key, objectName);
    if (value == nullptr) return false;
    if (!JsonReader_isArray(value)) return schemaFail(key, "expected array");
    if (JsonReader_arrayLength(value) != expectedLength) return schemaFail(key, "array length mismatch");
    *out = value;
    return true;
}

static bool strictArrayNumber(JsonValue* array, int index, double min, double max, double* out) {
    JsonValue* value = JsonReader_getArrayElement(array, index);
    if (!JsonReader_isNumber(value) || !isfinite(JsonReader_getDouble(value))) return schemaFail("array element", "expected finite number");
    double number = JsonReader_getDouble(value);
    if (number < min || number > max) return schemaFail("array element", "number out of range");
    *out = number;
    return true;
}

static bool strictArrayInteger(JsonValue* array, int index, int64_t min, int64_t max, int64_t* out) {
    double number = 0.0;
    if (!strictArrayNumber(array, index, (double) min, (double) max, &number)) return false;
    if ((double) (int64_t) number != number) return schemaFail("array element", "expected integer");
    *out = (int64_t) number;
    return true;
}

// Legacy v1 logs predate strict validation. Keep their original permissive
// keyboard-only parser; strictness applies to v2 and to container frame keys.
static void parseKeyArrayLenient(JsonValue* frameObject, const char* key, int32_t** out) {
    *out = nullptr;
    if (!JsonReader_isObject(frameObject)) return;
    JsonValue* array = JsonReader_getJsonValueByKey(frameObject, key);
    if (!JsonReader_isArray(array)) return;
    repeat(JsonReader_arrayLength(array), i) {
        JsonValue* element = JsonReader_getArrayElement(array, (int) i);
        if (JsonReader_isNumber(element)) arrput(*out, (int32_t) JsonReader_getInt(element));
    }
}

static bool parseKeyArrayStrict(JsonValue* frameObject, const char* key, int32_t** out) {
    *out = nullptr;
    JsonValue* array = requiredField(frameObject, key, "frame");
    if (array == nullptr) return false;
    if (!JsonReader_isArray(array)) return schemaFail(key, "expected array");
    repeat(JsonReader_arrayLength(array), i) {
        int64_t keyCode = 0;
        if (!strictArrayInteger(array, (int) i, 0, GML_KEY_COUNT - 1, &keyCode)) return false;
        arrput(*out, (int32_t) keyCode);
    }
    return true;
}

static bool parseCanonicalIntegerKey(const char* key, int64_t maxValue, int32_t* out) {
    if (key == nullptr || key[0] == '\0') return false;
    for (const char* p = key; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') return false;
    }

    errno = 0;
    char* end = nullptr;
    long long parsed = strtoll(key, &end, 10);
    if (errno == ERANGE || end == key || *end != '\0' || parsed < 0 || parsed > maxValue || parsed > INT32_MAX) return false;

    char canonical[32];
    snprintf(canonical, sizeof(canonical), "%lld", parsed);
    if (strcmp(canonical, key) != 0) return false;

    *out = (int32_t) parsed;
    return true;
}

static bool parseMouseStrict(JsonValue* frameObject, InputFrame* out) {
    static const char* const mouseKeys[] = {
        "x", "y", "screenX", "screenY", "normalizedX", "normalizedY",
        "buttons", "buttonsPressed", "buttonsReleased", "wheelUp", "wheelDown",
        "currentButton", "lastButton"
    };
    JsonValue* mouse = requiredField(frameObject, "mouse", "frame");
    if (mouse == nullptr) return false;
    if (!JsonReader_isObject(mouse)) return schemaFail("mouse", "expected object");
    if (!validateObjectKeys(mouse, mouseKeys, (int) (sizeof(mouseKeys) / sizeof(mouseKeys[0])), "mouse")) return false;

    out->hasMouse = true;
    if (!strictNumberField(mouse, "x", "mouse", &out->mouseX)) return false;
    if (!strictNumberField(mouse, "y", "mouse", &out->mouseY)) return false;
    if (!strictNumberField(mouse, "screenX", "mouse", &out->mouseScreenX)) return false;
    if (!strictNumberField(mouse, "screenY", "mouse", &out->mouseScreenY)) return false;
    if (!strictNumberField(mouse, "normalizedX", "mouse", &out->mouseNormalizedX)) return false;
    if (!strictNumberField(mouse, "normalizedY", "mouse", &out->mouseNormalizedY)) return false;

    int64_t mask = 0, pressed = 0, released = 0, current = 0, last = 0;
    const int64_t maxMouseMask = (1 << GML_MOUSE_BUTTON_COUNT) - 1;
    if (!strictIntegerField(mouse, "buttons", "mouse", 0, maxMouseMask, &mask)) return false;
    if (!strictIntegerField(mouse, "buttonsPressed", "mouse", 0, maxMouseMask, &pressed)) return false;
    if (!strictIntegerField(mouse, "buttonsReleased", "mouse", 0, maxMouseMask, &released)) return false;
    if (!strictBoolField(mouse, "wheelUp", "mouse", &out->mouseWheelUp)) return false;
    if (!strictBoolField(mouse, "wheelDown", "mouse", &out->mouseWheelDown)) return false;
    if (!strictIntegerField(mouse, "currentButton", "mouse", 0, GML_MOUSE_BUTTONS - 1, &current)) return false;
    if (!strictIntegerField(mouse, "lastButton", "mouse", 0, GML_MOUSE_BUTTONS - 1, &last)) return false;

    out->mouseButtonMask = (uint32_t) mask;
    out->mouseButtonPressedMask = (uint32_t) pressed;
    out->mouseButtonReleasedMask = (uint32_t) released;
    out->hasMouseButtonEdges = true;
    out->mouseCurrentButton = (int32_t) current;
    out->mouseLastButton = (int32_t) last;
    return true;
}

static bool parseGamepadMetadataStrict(JsonValue* gamepads, uint32_t connectedMask, InputFrame* out) {
    static const char* const metadataEntryKeys[] = {"description", "guid"};
    JsonValue* metadataObject = requiredField(gamepads, "metadata", "gamepads");
    if (metadataObject == nullptr) return false;
    if (!JsonReader_isObject(metadataObject)) return schemaFail("metadata", "expected object");

    uint32_t metadataMask = 0;
    int count = JsonReader_objectLength(metadataObject);
    repeat(count, entryIndex) {
        const char* slotKey = JsonReader_getJsonKeyByIndex(metadataObject, (int) entryIndex);
        int32_t slot = -1;
        if (!parseCanonicalIntegerKey(slotKey, MAX_GAMEPADS - 1, &slot)) {
            return schemaFail("metadata", "non-canonical or out-of-range slot key");
        }
        if ((metadataMask & (1u << slot)) != 0) return schemaFail("metadata", "duplicate slot key");
        if ((connectedMask & (1u << slot)) == 0) return schemaFail("metadata", "metadata for disconnected slot");
        metadataMask |= 1u << slot;

        JsonValue* entry = JsonReader_getJsonValueByIndex(metadataObject, (int) entryIndex);
        if (!JsonReader_isObject(entry)) return schemaFail("metadata entry", "expected object");
        if (!validateObjectKeys(entry, metadataEntryKeys, 2, "metadata entry")) return false;

        const char* description = nullptr;
        const char* guid = nullptr;
        if (!strictStringField(entry, "description", "metadata entry", 255, &description)) return false;
        if (!strictStringField(entry, "guid", "metadata entry", 63, &guid)) return false;

        InputGamepadMetadata metadata = {0};
        metadata.slot = slot;
        snprintf(metadata.description, sizeof(metadata.description), "%s", description);
        snprintf(metadata.guid, sizeof(metadata.guid), "%s", guid);
        arrput(out->gamepadMetadata, metadata);
    }

    // Metadata is sparse and connection-scoped: entries are required on a
    // connectivity rising edge and omitted while that connection persists.
    // Per-frame schema validation can only prove entries belong to connected
    // slots; the dense container loader validates the rising-edge timeline.
    (void) metadataMask;
    return true;
}

static bool parseGamepadsStrict(JsonValue* frameObject, InputFrame* out) {
    static const char* const gamepadKeys[] = {"connectedMask", "buttonMasks", "axes", "triggerValues", "metadata"};
    JsonValue* gamepads = requiredField(frameObject, "gamepads", "frame");
    if (gamepads == nullptr) return false;
    if (!JsonReader_isObject(gamepads)) return schemaFail("gamepads", "expected object");
    if (!validateObjectKeys(gamepads, gamepadKeys, (int) (sizeof(gamepadKeys) / sizeof(gamepadKeys[0])), "gamepads")) return false;

    int64_t connectedMask = 0;
    if (!strictIntegerField(gamepads, "connectedMask", "gamepads", 0, (1 << MAX_GAMEPADS) - 1, &connectedMask)) return false;
    out->gamepadConnectedMask = (uint32_t) connectedMask;

    JsonValue* buttonMasks = nullptr;
    if (!strictArrayField(gamepads, "buttonMasks", "gamepads", MAX_GAMEPADS, &buttonMasks)) return false;
    const int64_t maxButtonMask = (1 << GP_BUTTON_COUNT) - 1;
    repeat(MAX_GAMEPADS, slotIndex) {
        int64_t mask = 0;
        if (!strictArrayInteger(buttonMasks, (int) slotIndex, 0, maxButtonMask, &mask)) return false;
        out->gamepadButtonMask[slotIndex] = (uint32_t) mask;
    }

    JsonValue* axes = nullptr;
    if (!strictArrayField(gamepads, "axes", "gamepads", MAX_GAMEPADS * GP_AXIS_COUNT, &axes)) return false;
    repeat(MAX_GAMEPADS * GP_AXIS_COUNT, flatIndex) {
        double axisValue = 0.0;
        // SDL divides -32768 by 32767, so a fully-negative physical axis can be
        // slightly below -1. Preserve that live value while still rejecting
        // corrupt out-of-band data.
        if (!strictArrayNumber(axes, (int) flatIndex, -1.00003052, 1.00003052, &axisValue)) return false;
        int slotIndex = (int) flatIndex / GP_AXIS_COUNT;
        int axis = (int) flatIndex % GP_AXIS_COUNT;
        out->gamepadAxisValues[slotIndex][axis] = (float) axisValue;
    }

    JsonValue* triggerValues = nullptr;
    if (!strictArrayField(gamepads, "triggerValues", "gamepads", MAX_GAMEPADS * 2, &triggerValues)) return false;
    repeat(MAX_GAMEPADS * 2, flatIndex) {
        double triggerValue = 0.0;
        if (!strictArrayNumber(triggerValues, (int) flatIndex, 0.0, 1.0, &triggerValue)) return false;
        int slotIndex = (int) flatIndex / 2;
        int trigger = (int) flatIndex % 2;
        out->gamepadTriggerValues[slotIndex][trigger] = (float) triggerValue;
    }

    if (!parseGamepadMetadataStrict(gamepads, out->gamepadConnectedMask, out)) return false;
    out->hasGamepads = true;
    return true;
}

// Parses one frame object. v1 objects contain only keysPressed/keysReleased and
// keep the legacy permissive keyboard path. v2 objects are strict: every
// required channel, field type, array length, numeric range, and object key must
// match the writer schema; malformed data is rejected instead of zero-filled.
static bool InputFrame_parseJson(JsonValue* value, InputFrame* out, bool extended) {
    if (!JsonReader_isObject(value) || out == nullptr) return false;
    memset(out, 0, sizeof(*out));

    if (!extended) {
        parseKeyArrayLenient(value, "keysPressed", &out->keysPressed);
        parseKeyArrayLenient(value, "keysReleased", &out->keysReleased);
        return true;
    }

    static const char* const frameKeys[] = {"keysPressed", "keysReleased", "mouse", "gamepads"};
    if (!validateObjectKeys(value, frameKeys, (int) (sizeof(frameKeys) / sizeof(frameKeys[0])), "frame")) return false;
    if (!parseKeyArrayStrict(value, "keysPressed", &out->keysPressed)) return false;
    if (!parseKeyArrayStrict(value, "keysReleased", &out->keysReleased)) return false;
    if (!parseMouseStrict(value, out)) return false;
    if (!parseGamepadsStrict(value, out)) return false;
    return true;
}

// ===[ Public frame serialization API ]===

bool InputRecording_writeFrame(FILE* file, const Runner* runner) {
    if (file == nullptr || runner == nullptr) return false;

    InputFrame frame = InputFrame_capture(runner, false, false, nullptr, false);
    JsonWriter writer = JsonWriter_create();
    InputFrame_writeJson(&frame, &writer);

    const char* output = JsonWriter_getOutput(&writer);
    size_t length = JsonWriter_getLength(&writer);
    bool success = fwrite(output, 1, length, file) == length && fputc('\n', file) != EOF;

    JsonWriter_free(&writer);
    InputFrame_destroy(&frame);
    return success;
}

static char* readFrameLine(FILE* file) {
    size_t capacity = 4096;
    size_t length = 0;
    char* buffer = (char*) safeMalloc(capacity);

    while (true) {
        if (length + 1 >= capacity) {
            capacity *= 2;
            buffer = (char*) safeRealloc(buffer, capacity);
        }

        int ch = fgetc(file);
        if (ch == EOF) {
            if (ferror(file) || length == 0) {
                free(buffer);
                return nullptr;
            }
            break;
        }
        if (ch == '\n') break;
        buffer[length++] = (char) ch;
    }

    buffer[length] = '\0';
    return buffer;
}

bool InputRecording_readFrame(FILE* file, Runner* runner) {
    if (file == nullptr || runner == nullptr) return false;

    char* contents = readFrameLine(file);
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

    InputFrame_apply(&frame, runner, false);
    InputFrame_destroy(&frame);
    return true;
}

// ===[ Recording / playback container ]===

static int compareCanonicalKeys(const void* a, const void* b) {
    const char* const* keyA = (const char* const*) a;
    const char* const* keyB = (const char* const*) b;
    return strcmp(*keyA, *keyB);
}

static const InputGamepadMetadata* findFrameMetadata(const InputFrame* frame, int32_t slot) {
    repeat(arrlen(frame->gamepadMetadata), metadataIndex) {
        const InputGamepadMetadata* metadata = &frame->gamepadMetadata[metadataIndex];
        if (metadata->slot == slot) return metadata;
    }
    return nullptr;
}

// Validate connection-scoped device identity across a dense v2 timeline:
// metadata must appear exactly on a connectivity rising edge, must not be
// redefined while that connection persists, and is discarded on disconnect.
static bool validateGamepadMetadataTimeline(const InputRecording* recording, const char* playbackFilePath) {
    int frameCount = recording->playbackFrameCount;
    repeat(MAX_GAMEPADS, slotIndex) {
        bool wasConnected = false;
        bool hasIdentity = false;
        repeat(frameCount, frameIndex) {
            const InputFrame* frame = &recording->playbackFrames[frameIndex];
            if (!frame->hasGamepads) {
                logError("Missing gamepad channel in frame %d in input recording file '%s'\n", (int) frameIndex, playbackFilePath);
                return false;
            }
            bool connected = (frame->gamepadConnectedMask & ((uint32_t) 1u << slotIndex)) != 0;
            const InputGamepadMetadata* metadata = findFrameMetadata(frame, (int32_t) slotIndex);

            if (!connected) {
                if (metadata != nullptr) {
                    logError("Metadata for disconnected gamepad slot %d in frame %d in input recording file '%s'\n", (int) slotIndex, (int) frameIndex, playbackFilePath);
                    return false;
                }
                hasIdentity = false;
                wasConnected = false;
                continue;
            }

            if (!wasConnected && metadata == nullptr) {
                logError("Missing connection metadata for gamepad slot %d in frame %d in input recording file '%s'\n", (int) slotIndex, (int) frameIndex, playbackFilePath);
                return false;
            }
            if (wasConnected && metadata != nullptr) {
                logError("Redefinition of immutable gamepad metadata for slot %d in frame %d in input recording file '%s'\n", (int) slotIndex, (int) frameIndex, playbackFilePath);
                return false;
            }
            if (metadata != nullptr) hasIdentity = true;
            if (!hasIdentity) {
                logError("Missing inherited gamepad metadata for slot %d in frame %d in input recording file '%s'\n", (int) slotIndex, (int) frameIndex, playbackFilePath);
                return false;
            }
            wasConnected = true;
        }
    }
    return true;
}

InputRecording* InputRecording_createRecorder(const char* filePath) {
    InputRecording* rec = (InputRecording *)safeCalloc(1, sizeof(InputRecording));
    rec->isRecording = true;
    rec->recordFilePath = filePath;
    rec->lastAppliedPlaybackFrame = -1;
    return rec;
}

InputRecording* InputRecording_tryCreatePlayer(const char* playbackFilePath, const char* recordFilePath) {
    JsonValue* root = nullptr;
    InputRecording* rec = nullptr;
    bool* seenFrames = nullptr;

    FILE* f = fopen(playbackFilePath, "rb");
    if (f == nullptr) {
        logError("Could not open input recording file '%s'\n", playbackFilePath);
        return nullptr;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        logError("Could not seek input recording file '%s'\n", playbackFilePath);
        fclose(f);
        return nullptr;
    }
    long fileSize = ftell(f);
    if (fileSize < 0 || fseek(f, 0, SEEK_SET) != 0) {
        logError("Could not measure input recording file '%s'\n", playbackFilePath);
        fclose(f);
        return nullptr;
    }

    char* contents = (char *)safeMalloc((size_t) fileSize + 1);
    size_t bytesRead = fread(contents, 1, (size_t) fileSize, f);
    fclose(f);
    if (bytesRead != (size_t) fileSize) {
        logError("Could not read input recording file '%s'\n", playbackFilePath);
        free(contents);
        return nullptr;
    }
    contents[fileSize] = '\0';

    root = JsonReader_parse(contents);
    free(contents);
    if (root == nullptr || !JsonReader_isObject(root)) {
        logError("Invalid JSON in input recording file '%s'\n", playbackFilePath);
        goto fail;
    }

    // v1 files are the original bare object keyed by frame number. v2 files
    // are versioned: {"version":2,"frames":{"0":{...}}}.
    int32_t formatVersion = INPUT_RECORDING_FORMAT_V1;
    JsonValue* framesRoot = root;
    JsonValue* versionValue = JsonReader_getJsonValueByKey(root, "version");
    if (JsonReader_isNumber(versionValue)) {
        double versionNumber = JsonReader_getDouble(versionValue);
        framesRoot = JsonReader_getJsonValueByKey(root, "frames");
        if (versionNumber != (double) INPUT_RECORDING_FORMAT_V2 || !JsonReader_isObject(framesRoot)) {
            logError("Unsupported input recording format version %.17g in '%s'\n", versionNumber, playbackFilePath);
            goto fail;
        }
        formatVersion = INPUT_RECORDING_FORMAT_V2;

        static const char* const containerKeys[] = {"version", "frames"};
        if (!validateObjectKeys(root, containerKeys, 2, "input recording container")) goto fail;
    }

    // Validate canonical decimal frame keys before sizing the playback array.
    // This rejects signs, whitespace, leading zeroes, trailing junk, overflow,
    // negative values, and non-numeric keys instead of letting strtol partially
    // parse them into plausible frame indices.
    int objectLen = JsonReader_objectLength(framesRoot);
    int32_t maxFrame = -1;
    const char** canonicalKeys = nullptr;
    if (objectLen > 0) canonicalKeys = (const char**) safeMalloc((size_t) objectLen * sizeof(const char*));
    repeat(objectLen, i) {
        const char* key = JsonReader_getJsonKeyByIndex(framesRoot, (int) i);
        int32_t frameNum = 0;
        if (!parseCanonicalIntegerKey(key, INT32_MAX - 1, &frameNum)) {
            logError("Invalid non-canonical frame key '%s' in input recording file '%s'\n", key != nullptr ? key : "(null)", playbackFilePath);
            free(canonicalKeys);
            goto fail;
        }
        canonicalKeys[i] = key;
        if (frameNum > maxFrame) maxFrame = frameNum;
    }

    // Canonical decimal integer keys make duplicates exact string duplicates.
    // Detect them before the v2 density check so the failure is diagnosed as a
    // duplicate rather than as a cardinality mismatch. Sorting avoids a huge
    // allocation indexed by a corrupt sparse frame number.
    if (objectLen > 1) {
        qsort(canonicalKeys, (size_t) objectLen, sizeof(const char*), compareCanonicalKeys);
        for (int i = 1; i < objectLen; i++) {
            if (strcmp(canonicalKeys[i - 1], canonicalKeys[i]) == 0) {
                logError("Duplicate frame key '%s' in input recording file '%s'\n", canonicalKeys[i], playbackFilePath);
                free(canonicalKeys);
                goto fail;
            }
        }
    }
    free(canonicalKeys);

    // v2 writers emit one dense record per stepped frame. Requiring exact
    // contiguous coverage before allocation also prevents a corrupt sparse
    // huge frame key from sizing an enormous mostly-empty playback array.
    if (formatVersion == INPUT_RECORDING_FORMAT_V2 && objectLen != maxFrame + 1) {
        logError("Invalid sparse v2 frame map in '%s' (%d keys, highest frame %d)\n", playbackFilePath, objectLen, maxFrame);
        goto fail;
    }

    rec = (InputRecording *)safeCalloc(1, sizeof(InputRecording));
    rec->isPlayback = true;
    rec->lastAppliedPlaybackFrame = -1;
    rec->playbackFrameCount = maxFrame + 1;
    rec->playbackFormatVersion = formatVersion;

    if (recordFilePath != nullptr) {
        rec->isRecording = true;
        rec->recordFilePath = recordFilePath;
    }

    if (rec->playbackFrameCount > 0) {
        rec->playbackFrames = (InputFrame *)safeCalloc((size_t) rec->playbackFrameCount, sizeof(InputFrame));
        seenFrames = (bool *)safeCalloc((size_t) rec->playbackFrameCount, sizeof(bool));
    }

    repeat(objectLen, i) {
        const char* key = JsonReader_getJsonKeyByIndex(framesRoot, (int) i);
        JsonValue* val = JsonReader_getJsonValueByIndex(framesRoot, (int) i);
        int32_t frameNum = 0;
        if (!parseCanonicalIntegerKey(key, INT32_MAX - 1, &frameNum)) goto fail; // already validated; defensive
        if (seenFrames[frameNum]) {
            logError("Duplicate frame key '%s' in input recording file '%s'\n", key, playbackFilePath);
            goto fail;
        }
        seenFrames[frameNum] = true;

        InputFrame inputFrame = {0};
        if (!InputFrame_parseJson(val, &inputFrame, formatVersion >= INPUT_RECORDING_FORMAT_V2)) {
            logError("Invalid frame object for frame %d in input recording file '%s'\n", frameNum, playbackFilePath);
            InputFrame_destroy(&inputFrame);
            goto fail;
        }

        rec->playbackFrames[frameNum] = inputFrame;
        if (inputFrame.hasMouse) rec->playbackHasMouse = true;
        if (inputFrame.hasGamepads) rec->playbackHasGamepads = true;
    }

    if (formatVersion == INPUT_RECORDING_FORMAT_V2 && !validateGamepadMetadataTimeline(rec, playbackFilePath)) goto fail;

    free(seenFrames);
    JsonReader_free(root);
    logInfo("InputRecording: Loaded %d frames (format v%d) from '%s'\n", rec->playbackFrameCount, formatVersion, playbackFilePath);
    return rec;

fail:
    free(seenFrames);
    if (root != nullptr) JsonReader_free(root);
    InputRecording_free(rec);
    return nullptr;
}

InputRecording* InputRecording_createPlayer(const char* playbackFilePath, const char* recordFilePath) {
    InputRecording* rec = InputRecording_tryCreatePlayer(playbackFilePath, recordFilePath);
    if (rec == nullptr) exit(1);
    return rec;
}

void InputRecording_free(InputRecording* recording) {
    if (recording == nullptr) return;

    if (recording->hasSegmentAnchorFrame) {
        InputFrame_destroy(&recording->segmentAnchorFrame);
        recording->hasSegmentAnchorFrame = false;
    }

    if (recording->recordedFrames != nullptr) {
        repeat(arrlen(recording->recordedFrames), i) {
            InputRecording_destroyOwnedFrame(recording, &recording->recordedFrames[i]);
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

void InputLiveStateSnapshot_capture(InputLiveStateSnapshot* snapshot, const Runner* runner) {
    if (snapshot == nullptr) return;
    ZERO_STRUCT(*snapshot);
    if (runner == nullptr) return;
    if (runner->keyboard != nullptr) {
        snapshot->keyboard = *runner->keyboard;
        snapshot->hasKeyboard = true;
    }
    if (runner->mouse != nullptr) {
        snapshot->mouse = *runner->mouse;
        snapshot->hasMouse = true;
    }
    if (runner->gamepads != nullptr) {
        snapshot->gamepads = *runner->gamepads;
        snapshot->hasGamepads = true;
    }
}

void InputLiveStateSnapshot_restore(const InputLiveStateSnapshot* snapshot, Runner* runner) {
    if (snapshot == nullptr || runner == nullptr) return;
    if (snapshot->hasKeyboard && runner->keyboard != nullptr) {
        *runner->keyboard = snapshot->keyboard;
    }
    if (snapshot->hasMouse && runner->mouse != nullptr) {
        *runner->mouse = snapshot->mouse;
    }
    if (snapshot->hasGamepads && runner->gamepads != nullptr) {
        *runner->gamepads = snapshot->gamepads;
    }
}

void InputRecording_applyPlaybackFrame(InputRecording* recording, Runner* runner, int frameNumber) {
    if (recording == nullptr || runner == nullptr) return;

    // Playback: apply the recorded input state for this stepped frame.
    if (!recording->isPlayback) return;
    if (frameNumber >= 0 && recording->playbackFrameCount > frameNumber) {
        InputFrame_apply(&recording->playbackFrames[frameNumber], runner, recording->filterSaveStateKeys);
        recording->lastAppliedPlaybackFrame = frameNumber;
    } else if (!recording->playbackEnded) {
        logInfo("InputRecording: Playback ended at frame %d (recorded %d frames)\n", frameNumber, recording->playbackFrameCount);
        recording->playbackEnded = true;
    }
}

void InputRecording_reapplyPlaybackMouse(InputRecording* recording, Runner* runner) {
    if (recording == nullptr || runner == nullptr || !recording->isPlayback) return;
    int32_t frame = recording->lastAppliedPlaybackFrame;
    if (frame < 0 || frame >= recording->playbackFrameCount) return;
    // Views/cameras can move during Runner_step, and game code may legally call
    // mouse_clear(). Draw needs only the cursor-position channel restored: the
    // recorded screen/normalized coordinates remain the input authority, while
    // room coordinates must be recomputed through the CURRENT post-step camera
    // geometry. Button/down/edge/wheel state is deliberately not reapplied;
    // resurrecting it here would erase mouse_clear() mutations made by the step.
    const InputFrame* playbackFrame = &recording->playbackFrames[frame];
    if (!playbackFrame->hasMouse || runner->mouse == nullptr) return;
    RunnerMouseState* mouse = runner->mouse;
    mouse->screenX = playbackFrame->mouseScreenX;
    mouse->screenY = playbackFrame->mouseScreenY;
    mouse->normalizedX = playbackFrame->mouseNormalizedX;
    mouse->normalizedY = playbackFrame->mouseNormalizedY;
    GMLReal roomX = (GMLReal) playbackFrame->mouseX;
    GMLReal roomY = (GMLReal) playbackFrame->mouseY;
    if (RunnerMouseMapping_computeRoomPosition(runner, mouse, &roomX, &roomY)) {
        mouse->roomX = roomX;
        mouse->roomY = roomY;
    }
}

void InputRecording_captureFrame(InputRecording* recording, Runner* runner) {
    if (recording == nullptr || runner == nullptr || !recording->isRecording) return;

    // Recording snapshots whatever input state is authoritative for the step
    // about to run. Restore handback callers deliberately invoke this only
    // after input neutralization and the first live pump have completed.
    size_t recordedCount = (size_t) arrlen(recording->recordedFrames);
    const InputFrame* previousFrame = recordedCount > 0 ? &recording->recordedFrames[recordedCount - 1]
        : recording->hasSegmentAnchorFrame ? &recording->segmentAnchorFrame
        : nullptr;
    bool recordingStart = recordedCount == 0 && !recording->hasSegmentAnchorFrame;
    InputFrame inputFrame = InputFrame_capture(runner, recording->filterDebugKeys, recording->filterSaveStateKeys, previousFrame, recordingStart);
    arrput(recording->recordedFrames, inputFrame);
    recording->leakCheckOutstandingFrames += 1;
}

void InputRecording_processFrame(InputRecording* recording, Runner* runner, int frameNumber) {
    InputRecording_applyPlaybackFrame(recording, runner, frameNumber);
    InputRecording_captureFrame(recording, runner);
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
        snprintf(frameKey, sizeof(frameKey), "%d", (int) (recording->recordingSegmentStartFrame + f));
        JsonWriter_key(&w, frameKey);

        InputFrame_writeJson(&recording->recordedFrames[f], &w);
    }

    JsonWriter_endObject(&w);
    JsonWriter_endObject(&w);

    // Write beside the destination and atomically rename into place. Quicksave
    // control flushes this artifact while the parent may already be reading it;
    // direct truncation would make a crash or write failure look like a valid
    // but corrupt branch tip. Keep this in lockstep with TimeRecording_save.
    char tempPath[4096];
    int tempPathLen = snprintf(tempPath, sizeof(tempPath), "%s.tmp.%d", recording->recordFilePath, bsGetProcessId());
    if (tempPathLen < 0 || tempPathLen >= (int) sizeof(tempPath)) {
        logWarn("Error: Input recording path too long for atomic temporary file\n");
        JsonWriter_free(&w);
        return false;
    }
    FILE* file = fopen(tempPath, "wb");
    if (file == nullptr) {
        logWarn("Error: Could not write temporary input recording to '%s'\n", tempPath);
        JsonWriter_free(&w);
        return false;
    }

    const char* output = JsonWriter_getOutput(&w);
    size_t len = JsonWriter_getLength(&w);
    bool writeOk = fwrite(output, 1, len, file) == len && fputc('\n', file) != EOF;
    if (fclose(file) != 0) writeOk = false;
    if (!writeOk) {
        logWarn("Error: Could not write input recording to '%s'\n", recording->recordFilePath);
        remove(tempPath);
        JsonWriter_free(&w);
        return false;
    }

    if (rename(tempPath, recording->recordFilePath) != 0) {
        // Windows does not replace an existing destination with rename(); POSIX
        // rename is atomic and normally takes the first branch on macOS/Linux.
        remove(recording->recordFilePath);
        if (rename(tempPath, recording->recordFilePath) != 0) {
            logWarn("Error: Could not replace input recording '%s'\n", recording->recordFilePath);
            remove(tempPath);
            JsonWriter_free(&w);
            return false;
        }
    }

    logInfo("InputRecording: Saved %d frames (format v%d) to '%s'\n", frameCount, INPUT_RECORDING_FORMAT_CURRENT, recording->recordFilePath);
    JsonWriter_free(&w);
    return true;
}


// ===[ TimeFrame helpers ]===

static void TimeFrame_destroy(TimeFrame* frame) {
    if (frame == nullptr) return;
    arrfree(frame->audioTrackPositions);
    frame->audioTrackPositions = nullptr;
    arrfree(frame->randomizeSeeds);
    frame->randomizeSeeds = nullptr;
}

// Ownership-fused destroy for the time channel; same coupling contract as
// InputRecording_destroyOwnedFrame.
static void TimeRecording_destroyOwnedFrame(TimeRecording* recording, TimeFrame* frame) {
    TimeFrame_destroy(frame);
    recording->leakCheckOutstandingFrames -= 1;
}

static TimeFrame TimeFrame_copy(const TimeFrame* source) {
    TimeFrame copy = {0};
    if (source == nullptr) return copy;
    copy.deltaTimeUs = source->deltaTimeUs;
    copy.osTimeMs = source->osTimeMs;
    copy.sessionTimeNs = source->sessionTimeNs;
    repeat(arrlen(source->audioTrackPositions), i) arrput(copy.audioTrackPositions, source->audioTrackPositions[i]);
    repeat(arrlen(source->randomizeSeeds), i) arrput(copy.randomizeSeeds, source->randomizeSeeds[i]);
    return copy;
}

static void TimeFrame_replaceRandomizeSeeds(TimeFrame* frame, const Runner* runner) {
    if (frame == nullptr || runner == nullptr) return;
    arrsetlen(frame->randomizeSeeds, 0);
    repeat(arrlen(runner->observedRandomizeSeeds), i) {
        arrput(frame->randomizeSeeds, runner->observedRandomizeSeeds[i]);
    }
}

static TimeFrame TimeFrame_capture(const Runner* runner) {
    TimeFrame frame = {0};
    if (runner == nullptr) return frame;

    // runner->deltaTime is a GML real in microseconds. The loop's division is
    // floating-point, so integral truncation here would falsify the observed
    // environment; preserve the exact fractional microsecond value.
    frame.deltaTimeUs = (double) runner->deltaTime;
    frame.osTimeMs = Runner_osTimeMs(runner);
    frame.sessionTimeNs = Runner_sessionTimeNanos(runner);
    repeat(arrlen(runner->observedRandomizeSeeds), i) {
        arrput(frame.randomizeSeeds, runner->observedRandomizeSeeds[i]);
    }

    if (runner->virtualAudioPositionsActive) {
        // Playback+record must copy the authoritative virtual channel, not the
        // best-effort physical backend cursor. The backend is only an output
        // approximation and may legally drift within the frame.
        repeat(arrlen(runner->virtualAudioPositions), i) {
            arrput(frame.audioTrackPositions, runner->virtualAudioPositions[i]);
        }
    } else {
        AudioSystem* audio = runner->audioSystem;
        if (audio != nullptr && audio->vtable != nullptr && audio->vtable->getTrackPositions != nullptr) {
            int32_t count = audio->vtable->getTrackPositions(audio, nullptr, 0);
            if (count > 0) {
                AudioTrackPosition* positions = (AudioTrackPosition*) safeCalloc((size_t) count, sizeof(AudioTrackPosition));
                int32_t written = audio->vtable->getTrackPositions(audio, positions, count);
                if (written < 0) written = 0;
                if (written > count) written = count;
                repeat(written, i) {
                    arrput(frame.audioTrackPositions, positions[i]);
                }
                free(positions);
            }
        }
    }

    return frame;
}

static void TimeFrame_apply(const TimeFrame* frame, Runner* runner) {
    if (frame == nullptr || runner == nullptr) return;
    Runner_setVirtualTimeEnvironment(
        runner,
        frame->deltaTimeUs,
        frame->osTimeMs,
        frame->sessionTimeNs,
        frame->audioTrackPositions,
        (size_t) arrlen(frame->audioTrackPositions),
        frame->randomizeSeeds,
        (size_t) arrlen(frame->randomizeSeeds)
    );
}

static void TimeFrame_writeJson(const TimeFrame* frame, JsonWriter* writer) {
    JsonWriter_beginObject(writer);
    JsonWriter_propertyDouble(writer, "deltaTime_us", frame->deltaTimeUs);
    JsonWriter_propertyDouble(writer, "os_time_ms", frame->osTimeMs);
    JsonWriter_propertyInt(writer, "session_time_ns", (int64_t) frame->sessionTimeNs);

    JsonWriter_key(writer, "audio_track_positions");
    JsonWriter_beginArray(writer);
    repeat(arrlen(frame->audioTrackPositions), i) {
        const AudioTrackPosition* position = &frame->audioTrackPositions[i];
        JsonWriter_beginObject(writer);
        JsonWriter_propertyInt(writer, "instanceId", position->instanceId);
        JsonWriter_propertyInt(writer, "soundIndex", position->soundIndex);
        JsonWriter_propertyDouble(writer, "position", (double) position->positionSeconds);
        JsonWriter_propertyBool(writer, "playing", position->playing);
        JsonWriter_propertyBool(writer, "looping", position->looping);
        // gain/pitch are optional in legacy logs. NaN is the internal "unknown"
        // sentinel and is deliberately not emitted because it is not valid JSON.
        if (isfinite((double) position->gain)) JsonWriter_propertyDouble(writer, "gain", (double) position->gain);
        if (isfinite((double) position->pitch)) JsonWriter_propertyDouble(writer, "pitch", (double) position->pitch);
        if (AudioTrackPosition_hasActiveFade(position)) {
            JsonWriter_propertyDouble(writer, "fade_start_gain", (double) position->fadeStartGain);
            JsonWriter_propertyDouble(writer, "fade_target_gain", (double) position->fadeTargetGain);
            JsonWriter_propertyDouble(writer, "fade_time_remaining_seconds", (double) position->fadeTimeRemainingSeconds);
            JsonWriter_propertyDouble(writer, "fade_total_time_seconds", (double) position->fadeTotalTimeSeconds);
        }
        JsonWriter_endObject(writer);
    }
    JsonWriter_endArray(writer);

    JsonWriter_key(writer, "randomize_seeds");
    JsonWriter_beginArray(writer);
    repeat(arrlen(frame->randomizeSeeds), i) {
        JsonWriter_int(writer, frame->randomizeSeeds[i]);
    }
    JsonWriter_endArray(writer);
    JsonWriter_endObject(writer);
}

static bool timeSchemaFail(const char* field, const char* problem) {
    logError("TimeRecording: invalid time frame schema at %s: %s\n", field, problem);
    return false;
}

static bool timeValidateObjectKeys(JsonValue* object, const char* const* allowedKeys, int allowedCount, const char* objectName) {
    int count = JsonReader_objectLength(object);
    repeat(count, i) {
        const char* key = JsonReader_getJsonKeyByIndex(object, (int) i);
        bool allowed = false;
        repeat(allowedCount, allowedIndex) {
            if (strcmp(key, allowedKeys[allowedIndex]) == 0) {
                allowed = true;
                break;
            }
        }
        if (!allowed) return timeSchemaFail(objectName, "unknown object key");

        repeat(i, prior) {
            if (strcmp(key, JsonReader_getJsonKeyByIndex(object, (int) prior)) == 0) {
                return timeSchemaFail(objectName, "duplicate object key");
            }
        }
    }
    return true;
}

static JsonValue* timeRequiredField(JsonValue* object, const char* key, const char* objectName) {
    JsonValue* value = JsonReader_getJsonValueByKey(object, key);
    if (value == nullptr) {
        timeSchemaFail(objectName, "missing required field");
        return nullptr;
    }
    return value;
}

static bool strictTimeNumberField(JsonValue* object, const char* key, const char* objectName, double* out) {
    JsonValue* value = timeRequiredField(object, key, objectName);
    if (value == nullptr) return false;
    if (!JsonReader_isNumber(value) || !isfinite(JsonReader_getDouble(value))) {
        return timeSchemaFail(key, "expected finite number");
    }
    *out = JsonReader_getDouble(value);
    return true;
}

static bool strictTimeIntegerField(JsonValue* object, const char* key, const char* objectName, int64_t min, int64_t max, int64_t* out) {
    double number = 0.0;
    if (!strictTimeNumberField(object, key, objectName, &number)) return false;
    if (number < (double) min || number > (double) max || (double) (int64_t) number != number) {
        return timeSchemaFail(key, "expected integer in range");
    }
    *out = (int64_t) number;
    return true;
}

static bool strictTimeBoolField(JsonValue* object, const char* key, const char* objectName, bool* out) {
    JsonValue* value = timeRequiredField(object, key, objectName);
    if (value == nullptr) return false;
    if (!JsonReader_isBool(value)) return timeSchemaFail(key, "expected boolean");
    *out = JsonReader_getBool(value);
    return true;
}

static bool strictTimeNumberValue(JsonValue* value, const char* key, double minimum, double maximum, double* out) {
    if (!JsonReader_isNumber(value) || !isfinite(JsonReader_getDouble(value))) {
        return timeSchemaFail(key, "expected finite number");
    }
    double number = JsonReader_getDouble(value);
    if (number < minimum || number > maximum) return timeSchemaFail(key, "number out of range");
    *out = number;
    return true;
}

static bool parseAudioTrackPositionsStrict(JsonValue* frameObject, TimeFrame* out) {
    static const char* const entryKeys[] = {"instanceId", "soundIndex", "position", "playing", "looping", "gain", "pitch", "fade_start_gain", "fade_target_gain", "fade_time_remaining_seconds", "fade_total_time_seconds"};
    JsonValue* positions = timeRequiredField(frameObject, "audio_track_positions", "time frame");
    if (positions == nullptr) return false;
    if (!JsonReader_isArray(positions)) return timeSchemaFail("audio_track_positions", "expected array");

    int count = JsonReader_arrayLength(positions);
    if (count < 0 || count > 4096) return timeSchemaFail("audio_track_positions", "array length out of range");

    repeat(count, entryIndex) {
        JsonValue* entry = JsonReader_getArrayElement(positions, entryIndex);
        if (!JsonReader_isObject(entry)) return timeSchemaFail("audio_track_positions entry", "expected object");
        if (!timeValidateObjectKeys(entry, entryKeys, 11, "audio_track_positions entry")) return false;

        int64_t instanceId = 0;
        int64_t soundIndex = 0;
        double positionSeconds = 0.0;
        bool playing = false;
        if (!strictTimeIntegerField(entry, "instanceId", "audio position", 1, INT32_MAX, &instanceId)) return false;
        if (!strictTimeIntegerField(entry, "soundIndex", "audio position", 0, INT32_MAX, &soundIndex)) return false;
        if (!strictTimeNumberField(entry, "position", "audio position", &positionSeconds)) return false;
        if (positionSeconds < 0.0 || positionSeconds > 1000000000.0) {
            return timeSchemaFail("position", "number out of range");
        }
        if (!strictTimeBoolField(entry, "playing", "audio position", &playing)) return false;
        bool looping = false;
        JsonValue* loopingValue = JsonReader_getJsonValueByKey(entry, "looping");
        if (loopingValue != nullptr) {
            if (!JsonReader_isBool(loopingValue)) return timeSchemaFail("looping", "expected boolean");
            looping = JsonReader_getBool(loopingValue);
        }
        float gain = NAN;
        JsonValue* gainValue = JsonReader_getJsonValueByKey(entry, "gain");
        if (gainValue != nullptr) {
            if (!JsonReader_isNumber(gainValue) || !isfinite(JsonReader_getDouble(gainValue))) {
                return timeSchemaFail("gain", "expected finite number");
            }
            double gainNumber = JsonReader_getDouble(gainValue);
            if (gainNumber < -1000000.0 || gainNumber > 1000000.0) return timeSchemaFail("gain", "number out of range");
            gain = (float) gainNumber;
        }
        float pitch = NAN;
        JsonValue* pitchValue = JsonReader_getJsonValueByKey(entry, "pitch");
        if (pitchValue != nullptr) {
            if (!JsonReader_isNumber(pitchValue) || !isfinite(JsonReader_getDouble(pitchValue))) {
                return timeSchemaFail("pitch", "expected finite number");
            }
            double pitchNumber = JsonReader_getDouble(pitchValue);
            if (pitchNumber < -1000000.0 || pitchNumber > 1000000.0) return timeSchemaFail("pitch", "number out of range");
            pitch = (float) pitchNumber;
        }

        JsonValue* fadeStartValue = JsonReader_getJsonValueByKey(entry, "fade_start_gain");
        JsonValue* fadeTargetValue = JsonReader_getJsonValueByKey(entry, "fade_target_gain");
        JsonValue* fadeRemainingValue = JsonReader_getJsonValueByKey(entry, "fade_time_remaining_seconds");
        JsonValue* fadeTotalValue = JsonReader_getJsonValueByKey(entry, "fade_total_time_seconds");
        int fadeFieldCount =
            (fadeStartValue != nullptr ? 1 : 0) +
            (fadeTargetValue != nullptr ? 1 : 0) +
            (fadeRemainingValue != nullptr ? 1 : 0) +
            (fadeTotalValue != nullptr ? 1 : 0);
        if (fadeFieldCount != 0 && fadeFieldCount != 4) {
            return timeSchemaFail("fade fields", "fade state must be complete or absent");
        }
        float fadeStartGain = 0.0f;
        float fadeTargetGain = 0.0f;
        float fadeTimeRemainingSeconds = 0.0f;
        float fadeTotalTimeSeconds = 0.0f;
        if (fadeFieldCount == 4) {
            // Backend fade times are float seconds derived from uint32 milliseconds.
            // float32(UINT32_MAX / 1000) rounds upward to 4294967.5, so that exact
            // representable value is the schema ceiling rather than the decimal ideal.
            double fadeStartNumber = 0.0;
            double fadeTargetNumber = 0.0;
            double fadeRemainingNumber = 0.0;
            double fadeTotalNumber = 0.0;
            if (!strictTimeNumberValue(fadeStartValue, "fade_start_gain", -1000000.0, 1000000.0, &fadeStartNumber)) return false;
            if (!strictTimeNumberValue(fadeTargetValue, "fade_target_gain", -1000000.0, 1000000.0, &fadeTargetNumber)) return false;
            if (!strictTimeNumberValue(fadeRemainingValue, "fade_time_remaining_seconds", 0.0, 4294967.5, &fadeRemainingNumber)) return false;
            if (!strictTimeNumberValue(fadeTotalValue, "fade_total_time_seconds", 0.0, 4294967.5, &fadeTotalNumber)) return false;
            if (fadeTotalNumber <= 0.0) return timeSchemaFail("fade_total_time_seconds", "number out of range");
            if (fadeRemainingNumber > fadeTotalNumber) {
                return timeSchemaFail("fade_time_remaining_seconds", "number out of range");
            }
            fadeStartGain = (float) fadeStartNumber;
            fadeTargetGain = (float) fadeTargetNumber;
            fadeTimeRemainingSeconds = (float) fadeRemainingNumber;
            fadeTotalTimeSeconds = (float) fadeTotalNumber;
        }

        repeat(arrlen(out->audioTrackPositions), prior) {
            if (out->audioTrackPositions[prior].instanceId == (int32_t) instanceId) {
                return timeSchemaFail("instanceId", "duplicate audio instance id");
            }
        }

        AudioTrackPosition position = {
            .instanceId = (int32_t) instanceId,
            .soundIndex = (int32_t) soundIndex,
            .positionSeconds = (float) positionSeconds,
            .playing = playing,
            .looping = looping,
            .gain = gain,
            .pitch = pitch,
            .fadeStartGain = fadeStartGain,
            .fadeTargetGain = fadeTargetGain,
            .fadeTimeRemainingSeconds = fadeTimeRemainingSeconds,
            .fadeTotalTimeSeconds = fadeTotalTimeSeconds,
        };
        arrput(out->audioTrackPositions, position);
    }
    return true;
}

static bool parseRandomizeSeedsStrict(JsonValue* frameObject, TimeFrame* out) {
    JsonValue* seeds = timeRequiredField(frameObject, "randomize_seeds", "time frame");
    if (seeds == nullptr) return false;
    if (!JsonReader_isArray(seeds)) return timeSchemaFail("randomize_seeds", "expected array");
    int count = JsonReader_arrayLength(seeds);
    if (count < 0 || count > 4096) return timeSchemaFail("randomize_seeds", "array length out of range");
    repeat(count, i) {
        JsonValue* value = JsonReader_getArrayElement(seeds, i);
        if (!JsonReader_isNumber(value)) return timeSchemaFail("randomize_seeds", "expected integer entries");
        double number = JsonReader_getDouble(value);
        if (!isfinite(number) || number < 0.0 || number > 4294967295.0 || (double) (uint32_t) number != number) {
            return timeSchemaFail("randomize_seeds", "seed integer out of range");
        }
        arrput(out->randomizeSeeds, (uint32_t) number);
    }
    return true;
}

static bool TimeFrame_parseJson(JsonValue* value, TimeFrame* out) {
    if (!JsonReader_isObject(value) || out == nullptr) return false;
    memset(out, 0, sizeof(*out));

    static const char* const frameKeys[] = {"deltaTime_us", "os_time_ms", "session_time_ns", "audio_track_positions", "randomize_seeds"};
    if (!timeValidateObjectKeys(value, frameKeys, 5, "time frame")) return false;

    // Permit up to one day in a single frame. That is far beyond any real
    // debugger pause while still rejecting corrupt huge deltas.
    if (!strictTimeNumberField(value, "deltaTime_us", "time frame", &out->deltaTimeUs)) return false;
    if (out->deltaTimeUs < 0.0 || out->deltaTimeUs > 86400000000.0) {
        return timeSchemaFail("deltaTime_us", "number out of range");
    }
    if (!strictTimeNumberField(value, "os_time_ms", "time frame", &out->osTimeMs)) return false;
    if (out->osTimeMs < 0.0 || out->osTimeMs > 1000000000000000.0) {
        return timeSchemaFail("os_time_ms", "number out of range");
    }
    int64_t sessionTime = 0;
    // JSON integers above 2^53 are not exactly representable as the reader's
    // double; reject them rather than silently rounding a deterministic clock.
    if (!strictTimeIntegerField(value, "session_time_ns", "time frame", 0, 9007199254740991LL, &sessionTime)) return false;
    out->sessionTimeNs = (uint64_t) sessionTime;
    if (!parseAudioTrackPositionsStrict(value, out)) return false;
    if (!parseRandomizeSeedsStrict(value, out)) return false;
    return true;
}

// ===[ Public time frame stream API ]===

bool TimeRecording_writeFrame(FILE* file, const Runner* runner) {
    if (file == nullptr || runner == nullptr) return false;

    TimeFrame frame = TimeFrame_capture(runner);
    JsonWriter writer = JsonWriter_create();
    TimeFrame_writeJson(&frame, &writer);

    const char* output = JsonWriter_getOutput(&writer);
    size_t length = JsonWriter_getLength(&writer);
    bool success = fwrite(output, 1, length, file) == length && fputc('\n', file) != EOF;

    JsonWriter_free(&writer);
    TimeFrame_destroy(&frame);
    return success;
}

bool TimeRecording_readFrame(FILE* file, Runner* runner) {
    if (file == nullptr || runner == nullptr) return false;

    char* contents = readFrameLine(file);
    if (contents == nullptr) return false;

    JsonValue* root = JsonReader_parse(contents);
    free(contents);
    if (!JsonReader_isObject(root)) {
        if (root != nullptr) JsonReader_free(root);
        return false;
    }

    TimeFrame frame = {0};
    bool parsed = TimeFrame_parseJson(root, &frame);
    JsonReader_free(root);
    if (!parsed) {
        TimeFrame_destroy(&frame);
        return false;
    }

    TimeFrame_apply(&frame, runner);
    TimeFrame_destroy(&frame);
    return true;
}

// ===[ Time recording / playback container ]===

TimeRecording* TimeRecording_createRecorder(const char* filePath) {
    TimeRecording* rec = (TimeRecording*) safeCalloc(1, sizeof(TimeRecording));
    rec->isRecording = true;
    rec->recordFilePath = filePath;
    return rec;
}

TimeRecording* TimeRecording_tryCreatePlayer(const char* playbackFilePath, const char* recordFilePath) {
    JsonValue* root = nullptr;
    TimeRecording* rec = nullptr;
    bool* seenFrames = nullptr;

    FILE* f = fopen(playbackFilePath, "rb");
    if (f == nullptr) {
        logError("Could not open time recording file '%s'\n", playbackFilePath);
        return nullptr;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        logError("Could not seek time recording file '%s'\n", playbackFilePath);
        fclose(f);
        return nullptr;
    }
    long fileSize = ftell(f);
    if (fileSize < 0 || fseek(f, 0, SEEK_SET) != 0) {
        logError("Could not measure time recording file '%s'\n", playbackFilePath);
        fclose(f);
        return nullptr;
    }

    char* contents = (char*) safeMalloc((size_t) fileSize + 1);
    size_t bytesRead = fread(contents, 1, (size_t) fileSize, f);
    fclose(f);
    if (bytesRead != (size_t) fileSize) {
        logError("Could not read time recording file '%s'\n", playbackFilePath);
        free(contents);
        return nullptr;
    }
    contents[fileSize] = '\0';

    root = JsonReader_parse(contents);
    free(contents);
    if (root == nullptr || !JsonReader_isObject(root)) {
        logError("Invalid JSON in time recording file '%s'\n", playbackFilePath);
        goto fail;
    }

    static const char* const containerKeys[] = {"version", "boot", "init", "frames"};
    if (!timeValidateObjectKeys(root, containerKeys, 4, "time recording container")) goto fail;

    JsonValue* versionValue = timeRequiredField(root, "version", "time recording container");
    if (versionValue == nullptr) goto fail;
    if (!JsonReader_isNumber(versionValue) || JsonReader_getDouble(versionValue) != (double) TIME_RECORDING_FORMAT_V2) {
        logError("Unsupported time recording format version in '%s'\n", playbackFilePath);
        goto fail;
    }

    rec = (TimeRecording*) safeCalloc(1, sizeof(TimeRecording));
    rec->isPlayback = true;
    if (recordFilePath != nullptr) {
        rec->isRecording = true;
        rec->recordFilePath = recordFilePath;
    }

    JsonValue* bootValue = JsonReader_getJsonValueByKey(root, "boot");
    if (bootValue != nullptr) {
        static const char* const bootKeys[] = {"initial_rng_seed"};
        if (!JsonReader_isObject(bootValue) ||
            !timeValidateObjectKeys(bootValue, bootKeys, 1, "time recording boot")) goto fail;
        int64_t initialSeed = 0;
        if (!strictTimeIntegerField(bootValue, "initial_rng_seed", "time recording boot", 0, 4294967295LL, &initialSeed)) goto fail;
        rec->initialRandomSeed = (uint32_t) initialSeed;
        rec->hasInitialRandomSeed = true;
    }

    JsonValue* initValue = timeRequiredField(root, "init", "time recording container");
    if (initValue == nullptr) goto fail;
    if (!TimeFrame_parseJson(initValue, &rec->playbackInitFrame)) {
        logError("Invalid init time object in time recording file '%s'\n", playbackFilePath);
        TimeFrame_destroy(&rec->playbackInitFrame);
        goto fail;
    }
    rec->hasPlaybackInitFrame = true;

    JsonValue* framesRoot = timeRequiredField(root, "frames", "time recording container");
    if (framesRoot == nullptr) goto fail;
    if (!JsonReader_isObject(framesRoot)) {
        logError("Invalid frames object in time recording file '%s'\n", playbackFilePath);
        goto fail;
    }

    int objectLen = JsonReader_objectLength(framesRoot);
    if (objectLen <= 0) {
        logError("Invalid empty frame map in time recording file '%s'\n", playbackFilePath);
        goto fail;
    }
    int32_t maxFrame = -1;
    const char** canonicalKeys = (const char**) safeMalloc((size_t) objectLen * sizeof(const char*));
    repeat(objectLen, i) {
        const char* key = JsonReader_getJsonKeyByIndex(framesRoot, (int) i);
        int32_t frameNum = 0;
        if (!parseCanonicalIntegerKey(key, INT32_MAX - 1, &frameNum)) {
            logError("Invalid non-canonical frame key '%s' in time recording file '%s'\n", key != nullptr ? key : "(null)", playbackFilePath);
            free(canonicalKeys);
            goto fail;
        }
        canonicalKeys[i] = key;
        if (frameNum > maxFrame) maxFrame = frameNum;
    }

    if (objectLen > 1) {
        qsort(canonicalKeys, (size_t) objectLen, sizeof(const char*), compareCanonicalKeys);
        for (int i = 1; i < objectLen; i++) {
            if (strcmp(canonicalKeys[i - 1], canonicalKeys[i]) == 0) {
                logError("Duplicate frame key '%s' in time recording file '%s'\n", canonicalKeys[i], playbackFilePath);
                free(canonicalKeys);
                goto fail;
            }
        }
    }
    free(canonicalKeys);

    // Time logs are dense by construction. Besides matching the writer, this
    // prevents a hostile sparse high key from allocating an enormous array.
    if (objectLen != maxFrame + 1) {
        logError("Invalid sparse frame map in time recording file '%s' (%d keys, highest frame %d)\n", playbackFilePath, objectLen, maxFrame);
        goto fail;
    }

    rec->playbackFrameCount = maxFrame + 1;
    rec->playbackFrames = (TimeFrame*) safeCalloc((size_t) rec->playbackFrameCount, sizeof(TimeFrame));
    seenFrames = (bool*) safeCalloc((size_t) rec->playbackFrameCount, sizeof(bool));

    repeat(objectLen, i) {
        const char* key = JsonReader_getJsonKeyByIndex(framesRoot, (int) i);
        JsonValue* val = JsonReader_getJsonValueByIndex(framesRoot, (int) i);
        int32_t frameNum = 0;
        if (!parseCanonicalIntegerKey(key, INT32_MAX - 1, &frameNum)) goto fail;
        if (seenFrames[frameNum]) {
            logError("Duplicate frame key '%s' in time recording file '%s'\n", key, playbackFilePath);
            goto fail;
        }
        seenFrames[frameNum] = true;

        TimeFrame timeFrame = {0};
        if (!TimeFrame_parseJson(val, &timeFrame)) {
            logError("Invalid time object for frame %d in time recording file '%s'\n", frameNum, playbackFilePath);
            TimeFrame_destroy(&timeFrame);
            goto fail;
        }
        rec->playbackFrames[frameNum] = timeFrame;
    }

    free(seenFrames);
    JsonReader_free(root);
    logInfo("TimeRecording: Loaded init + %d frames (format v%d) from '%s'\n", rec->playbackFrameCount, TIME_RECORDING_FORMAT_V2, playbackFilePath);
    return rec;

fail:
    free(seenFrames);
    if (root != nullptr) JsonReader_free(root);
    TimeRecording_free(rec);
    return nullptr;
}

TimeRecording* TimeRecording_createPlayer(const char* playbackFilePath, const char* recordFilePath) {
    TimeRecording* rec = TimeRecording_tryCreatePlayer(playbackFilePath, recordFilePath);
    if (rec == nullptr) exit(1);
    return rec;
}

bool TimeRecording_tryReadInitialRandomSeed(const char* playbackFilePath, uint32_t* outSeed) {
    if (outSeed != nullptr) *outSeed = 0;
    if (playbackFilePath == nullptr || outSeed == nullptr) return false;
    // Startup needs this value before Runner construction. Reusing the strict
    // loader keeps boot provenance and frame validation in one schema; restore
    // startup already parses the same artifact immediately afterwards.
    TimeRecording* rec = TimeRecording_tryCreatePlayer(playbackFilePath, nullptr);
    if (rec == nullptr) return false;
    bool ok = rec->hasInitialRandomSeed;
    if (ok) *outSeed = rec->initialRandomSeed;
    TimeRecording_free(rec);
    return ok;
}

void TimeRecording_free(TimeRecording* recording) {
    if (recording == nullptr) return;

    if (recording->hasSegmentAnchorFrame) TimeFrame_destroy(&recording->segmentAnchorFrame);
    recording->hasSegmentAnchorFrame = false;
    if (recording->hasRecordedInitFrame) TimeFrame_destroy(&recording->recordedInitFrame);
    if (recording->hasPlaybackInitFrame) TimeFrame_destroy(&recording->playbackInitFrame);

    if (recording->recordedFrames != nullptr) {
        repeat(arrlen(recording->recordedFrames), i) {
            TimeRecording_destroyOwnedFrame(recording, &recording->recordedFrames[i]);
        }
        arrfree(recording->recordedFrames);
    }

    if (recording->playbackFrames != nullptr) {
        repeat(recording->playbackFrameCount, i) {
            TimeFrame_destroy(&recording->playbackFrames[i]);
        }
        free(recording->playbackFrames);
    }

    free(recording);
}

static bool TimeRecording_hasPlaybackRandomizeSeeds(const TimeRecording* recording) {
    if (recording == nullptr || !recording->isPlayback) return false;
    if (recording->hasPlaybackInitFrame && arrlen(recording->playbackInitFrame.randomizeSeeds) > 0) return true;
    int32_t playbackFrameCount = recording->playbackFrameCount;
    repeat(playbackFrameCount, frame) {
        if (arrlen(recording->playbackFrames[frame].randomizeSeeds) > 0) return true;
    }
    return false;
}

void TimeRecording_prepareInit(TimeRecording* recording, Runner* runner) {
    if (recording == nullptr || runner == nullptr) return;
    runner->timeEventRecordingEnabled = recording->isRecording;
    Runner_clearObservedRandomizeSeeds(runner);

    // Mode-scoped randomize semantics: explicit --seed always selects the
    // upstream dead-randomize compatibility mode. Otherwise, entropy machinery
    // is active for live interactive recordings, for playback logs carrying v2
    // boot RNG provenance, and for legacy playback logs containing recorded
    // randomize seeds. Those seeds are replay artifact data, not host entropy.
    // Legacy playback with no recorded randomize seeds remains dead-randomize
    // rather than inventing entropy its artifact does not contain.
    bool playbackHadInitialRandomSeed = recording->isPlayback && recording->hasInitialRandomSeed;
    uint32_t playbackInitialRandomSeed = recording->initialRandomSeed;
    bool playbackHasRecordedRandomizeSeeds = TimeRecording_hasPlaybackRandomizeSeeds(recording);
    bool entropyEnabled = !runner->fixedSeedMode;
    if (recording->isPlayback && !playbackHadInitialRandomSeed && !playbackHasRecordedRandomizeSeeds) entropyEnabled = false;
    runner->randomizeEntropyEnabled = entropyEnabled;

    if (recording->isPlayback && recording->hasPlaybackInitFrame) {
        if (playbackHadInitialRandomSeed && !runner->fixedSeedMode) {
            // Boot RNG provenance is replay data, not a host entropy draw. The
            // first random()/irandom() call must reproduce the source branch
            // even before any randomize() event occurs.
            Random_setSeed(&runner->random, playbackInitialRandomSeed);
            runner->initialRandomSeed = playbackInitialRandomSeed;
        }
        TimeFrame_apply(&recording->playbackInitFrame, runner);
        if (recording->isRecording) {
            if (recording->hasRecordedInitFrame) TimeFrame_destroy(&recording->recordedInitFrame);
            recording->recordedInitFrame = TimeFrame_copy(&recording->playbackInitFrame);
            recording->hasRecordedInitFrame = true;
            recording->hasInitialRandomSeed = false;
            // Playback+record copies boot provenance only when the source
            // artifact carried it. Enabling legacy recorded randomize seeds does
            // not turn the deterministic fallback boot seed into invented
            // provenance.
            if (entropyEnabled && playbackHadInitialRandomSeed) {
                recording->initialRandomSeed = playbackInitialRandomSeed;
                recording->hasInitialRandomSeed = true;
            }
        }
    } else if (recording->isRecording) {
        recording->hasInitialRandomSeed = false;
        if (entropyEnabled) {
            recording->initialRandomSeed = runner->initialRandomSeed;
            recording->hasInitialRandomSeed = true;
        }
        if (recording->hasRecordedInitFrame) TimeFrame_destroy(&recording->recordedInitFrame);
        recording->recordedInitFrame = TimeFrame_capture(runner);
        // Runner_initFirstRoom assigns gameStartTime at the start of init. The
        // init bootstrap therefore uses session zero by definition rather than
        // accidentally subtracting the runner's still-zero gameStartTime.
        recording->recordedInitFrame.sessionTimeNs = 0;
        recording->hasRecordedInitFrame = true;
    }
}

void TimeRecording_finishInit(TimeRecording* recording, Runner* runner) {
    if (recording == nullptr || runner == nullptr) return;
    if (recording->isRecording && recording->hasRecordedInitFrame) {
        TimeFrame_replaceRandomizeSeeds(&recording->recordedInitFrame, runner);
    }
    Runner_clearObservedRandomizeSeeds(runner);
}

AudioTrackPosition* TimeRecording_copyHandbackAudioPositions(const TimeRecording* recording, const Runner* runner) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return nullptr;

    // At the playback-exhaustion iteration runner->deltaTime has already been
    // overwritten with the host wall-clock cost of fast-forwarding the prior
    // frame. The terminal recorded TimeFrame is the only authoritative virtual
    // frame delta for advancing the frame-start virtual voice table to the
    // interactive handback boundary. Non-playback/test lanes retain the runner
    // fallback, clamped nonnegative.
    double deltaTimeUs = (double) runner->deltaTime;
    const TimeFrame* terminalTimeFrame = TimeRecording_terminalContinuationFrame(recording);
    if (terminalTimeFrame != nullptr) {
        deltaTimeUs = terminalTimeFrame->deltaTimeUs;
    }
    if (!isfinite(deltaTimeUs) || deltaTimeUs < 0.0) deltaTimeUs = 0.0;

    float positionDeltaSeconds = (float) (deltaTimeUs / 1000000.0);
    float fadeDeltaSeconds = positionDeltaSeconds > 0.1f ? 0.1f : positionDeltaSeconds;
    AudioTrackPosition* positions = nullptr;
    repeat(arrlen(runner->virtualAudioPositions), audioIndex) {
        AudioTrackPosition position = runner->virtualAudioPositions[audioIndex];
        AudioTrackPosition_advanceVirtual(&position, positionDeltaSeconds, fadeDeltaSeconds);
        arrput(positions, position);
    }
    return positions;
}

static void TimeRecording_applyDeterministicContinuation(TimeRecording* recording, Runner* runner) {
    if (recording == nullptr || runner == nullptr) return;
    const TimeFrame* terminal = TimeRecording_terminalContinuationFrame(recording);
    if (terminal == nullptr) return;

    // The oracle continuation has no recorded per-frame authority. Repeating
    // the terminal frame delta is the least-inventive deterministic policy:
    // canonical oracle logs are constant-rate, and interactive behavior is
    // unchanged because this path requires the explicit test-only CLI mode.
    double deltaTimeUs = terminal->deltaTimeUs;
    TimeFrame frame = {0};
    frame.deltaTimeUs = deltaTimeUs;

    double osBase = runner->virtualTimeEnabled ? runner->virtualOsTimeMs : terminal->osTimeMs;
    double sessionBase = runner->virtualTimeEnabled ? runner->virtualSessionNanos : (double) terminal->sessionTimeNs;
    frame.osTimeMs = osBase + deltaTimeUs / 1000.0;
    frame.sessionTimeNs = (uint64_t) llround(sessionBase + deltaTimeUs * 1000.0);

    // Audio mutations made by GML during prior continuation frames live in the
    // runner's virtual table. Carry that table forward and advance audible
    // cursors plus gain ramps by the same deterministic delta; absent voices
    // remain absent. The desktop loop caps per-frame audio integration at
    // 100 ms, so the virtual clock uses that same cap for fade advancement
    // while cursor positions keep the full frame delta.
    float positionDeltaSeconds = (float) (deltaTimeUs / 1000000.0);
    float fadeDeltaSeconds = positionDeltaSeconds > 0.1f ? 0.1f : positionDeltaSeconds;
    if (runner->virtualAudioPositionsActive) {
        repeat(arrlen(runner->virtualAudioPositions), i) {
            AudioTrackPosition position = runner->virtualAudioPositions[i];
            AudioTrackPosition_advanceVirtual(&position, positionDeltaSeconds, fadeDeltaSeconds);
            arrput(frame.audioTrackPositions, position);
        }
    } else {
        repeat(arrlen(terminal->audioTrackPositions), i) {
            AudioTrackPosition position = terminal->audioTrackPositions[i];
            AudioTrackPosition_advanceVirtual(&position, positionDeltaSeconds, fadeDeltaSeconds);
            arrput(frame.audioTrackPositions, position);
        }
    }

    // Do not reuse terminal randomize seeds: they were consumed by their own
    // recorded frame. An empty table makes any continuation randomize fall back
    // to the now-deterministic virtual session clock.
    TimeFrame_apply(&frame, runner);
    arrfree(frame.audioTrackPositions);
}

void TimeRecording_applyPlaybackFrame(TimeRecording* recording, Runner* runner, int frameNumber) {
    if (recording == nullptr || runner == nullptr) return;
    runner->timeEventRecordingEnabled = recording->isRecording;
    if (!recording->isPlayback) return;

    // Virtualize first: the later capture observes exactly what the sim can
    // observe this frame, which makes playback+record continuation logs valid.
    if (frameNumber >= 0 && recording->playbackFrameCount > frameNumber) {
        TimeFrame_apply(&recording->playbackFrames[frameNumber], runner);
        return;
    }

    if (!recording->playbackEnded) {
        logInfo("TimeRecording: Playback ended at frame %d (recorded %d frames)%s\n",
            frameNumber, recording->playbackFrameCount,
            recording->deterministicContinuation ? "; deterministic continuation time enabled" : "");
        recording->playbackEnded = true;
        if (!recording->deterministicContinuation) {
            Runner_releaseVirtualTimeFrame(runner);
        }
    }
    if (recording->deterministicContinuation) {
        TimeRecording_applyDeterministicContinuation(recording, runner);
    }
}

void TimeRecording_captureFrame(TimeRecording* recording, Runner* runner) {
    if (recording == nullptr || runner == nullptr) return;
    runner->timeEventRecordingEnabled = recording->isRecording;
    if (!recording->isRecording) return;
    TimeFrame timeFrame = TimeFrame_capture(runner);
    arrput(recording->recordedFrames, timeFrame);
    recording->leakCheckOutstandingFrames += 1;
    recording->frameEntropyPendingFinalize = true;
}

void TimeRecording_processFrame(TimeRecording* recording, Runner* runner, int frameNumber) {
    TimeRecording_applyPlaybackFrame(recording, runner, frameNumber);
    TimeRecording_captureFrame(recording, runner);
}

void TimeRecording_finishFrame(TimeRecording* recording, Runner* runner) {
    if (recording == nullptr || runner == nullptr) return;
    // Non-stepped/paused loop iterations do not create a new time frame. They
    // must neither overwrite the previous frame's finalized entropy nor clear
    // entropy accumulated while waiting; that entropy is carried forward into
    // the next stepped frame. Only a newly captured frame may be finalized.
    if (!recording->frameEntropyPendingFinalize) return;
    if (recording->isRecording && arrlen(recording->recordedFrames) > 0) {
        int32_t last = (int32_t) arrlen(recording->recordedFrames) - 1;
        TimeFrame_replaceRandomizeSeeds(&recording->recordedFrames[last], runner);
    }
    recording->frameEntropyPendingFinalize = false;
    Runner_clearObservedRandomizeSeeds(runner);
}

bool TimeRecording_save(TimeRecording* recording) {
    if (recording == nullptr || !recording->isRecording || recording->recordFilePath == nullptr) return false;
    if (!recording->hasRecordedInitFrame) {
        logWarn("Error: Refusing to write time recording without an init time frame\n");
        return false;
    }

    int32_t frameCount = (int32_t) arrlen(recording->recordedFrames);

    JsonWriter w = JsonWriter_create();
    JsonWriter_beginObject(&w);
    JsonWriter_propertyInt(&w, "version", TIME_RECORDING_FORMAT_CURRENT);
    if (recording->hasInitialRandomSeed) {
        JsonWriter_key(&w, "boot");
        JsonWriter_beginObject(&w);
        JsonWriter_propertyInt(&w, "initial_rng_seed", (int64_t) recording->initialRandomSeed);
        JsonWriter_endObject(&w);
    }
    JsonWriter_key(&w, "init");
    TimeFrame_writeJson(&recording->recordedInitFrame, &w);
    JsonWriter_key(&w, "frames");
    JsonWriter_beginObject(&w);

    repeat(frameCount, f) {
        char frameKey[16];
        snprintf(frameKey, sizeof(frameKey), "%d", (int) (recording->recordingSegmentStartFrame + f));
        JsonWriter_key(&w, frameKey);
        TimeFrame_writeJson(&recording->recordedFrames[f], &w);
    }

    JsonWriter_endObject(&w);
    JsonWriter_endObject(&w);

    // Write the complete artifact beside the destination and atomically rename
    // it into place. Playback+record may intentionally rewrite the input time
    // artifact at shutdown; a crash or write failure must not leave a truncated
    // artifact behind.
    char tempPath[4096];
    int tempPathLen = snprintf(tempPath, sizeof(tempPath), "%s.tmp.%d", recording->recordFilePath, bsGetProcessId());
    if (tempPathLen < 0 || tempPathLen >= (int) sizeof(tempPath)) {
        logWarn("Error: Time recording path too long for atomic temporary file\n");
        JsonWriter_free(&w);
        return false;
    }
    FILE* file = fopen(tempPath, "wb");
    if (file == nullptr) {
        logWarn("Error: Could not write temporary time recording to '%s'\n", tempPath);
        JsonWriter_free(&w);
        return false;
    }

    const char* output = JsonWriter_getOutput(&w);
    size_t len = JsonWriter_getLength(&w);
    bool writeOk = fwrite(output, 1, len, file) == len && fputc('\n', file) != EOF;
    if (fclose(file) != 0) writeOk = false;
    if (!writeOk) {
        logWarn("Error: Could not write time recording to '%s'\n", recording->recordFilePath);
        remove(tempPath);
        JsonWriter_free(&w);
        return false;
    }

    if (rename(tempPath, recording->recordFilePath) != 0) {
        // Windows does not replace an existing destination with rename(); POSIX
        // rename is atomic and normally takes the first branch on macOS/Linux.
        remove(recording->recordFilePath);
        if (rename(tempPath, recording->recordFilePath) != 0) {
            logWarn("Error: Could not replace time recording '%s'\n", recording->recordFilePath);
            remove(tempPath);
            JsonWriter_free(&w);
            return false;
        }
    }

    logInfo("TimeRecording: Saved init + %d frames (format v%d) to '%s'\n", frameCount, TIME_RECORDING_FORMAT_CURRENT, recording->recordFilePath);
    JsonWriter_free(&w);
    return true;
}

// ===[ Checkpoint recording reload (R7) ]===

// Deep-copy one input frame: scalar channels by value, every stb_ds array
// reallocated so the copy never aliases the source or any sibling copy.
static InputFrame InputFrame_copy(const InputFrame* source) {
    InputFrame copy = {0};
    if (source == nullptr) return copy;
    copy = *source;
    copy.keysPressed = nullptr;
    copy.keysReleased = nullptr;
    copy.gamepadMetadata = nullptr;
    repeat(arrlen(source->keysPressed), i) arrput(copy.keysPressed, source->keysPressed[i]);
    repeat(arrlen(source->keysReleased), i) arrput(copy.keysReleased, source->keysReleased[i]);
    repeat(arrlen(source->gamepadMetadata), i) arrput(copy.gamepadMetadata, source->gamepadMetadata[i]);
    return copy;
}


// ===[ Segmented checkpoint recording ownership ]===

static char* readWholeRecordingFile(const char* path, const char* label) {
    FILE* file = fopen(path, "rb");
    if (file == nullptr) {
        logError("Could not open %s file '%s'\n", label, path);
        return nullptr;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        logError("Could not seek %s file '%s'\n", label, path);
        fclose(file);
        return nullptr;
    }
    long fileSize = ftell(file);
    if (fileSize < 0 || fseek(file, 0, SEEK_SET) != 0) {
        logError("Could not measure %s file '%s'\n", label, path);
        fclose(file);
        return nullptr;
    }
    char* contents = (char*) safeMalloc((size_t) fileSize + 1);
    size_t bytesRead = fread(contents, 1, (size_t) fileSize, file);
    fclose(file);
    if (bytesRead != (size_t) fileSize) {
        logError("Could not read %s file '%s'\n", label, path);
        free(contents);
        return nullptr;
    }
    contents[fileSize] = '\0';
    return contents;
}

static int compareSegmentFrameNumbers(const void* a, const void* b) {
    int32_t frameA = *(const int32_t*) a;
    int32_t frameB = *(const int32_t*) b;
    return frameA < frameB ? -1 : frameA > frameB ? 1 : 0;
}

// Validate that one segment's canonical keys form exactly the contiguous
// absolute range [start, checkpointFrameCount). A zero-length range is legal
// only at the checkpoint boundary itself and carries no keys at all.
static bool collectContiguousSegmentKeys(JsonValue* framesRoot, int32_t checkpointFrameCount,
    const char* path, const char* label, int32_t* outStartFrame, int32_t* outFrameCount, int32_t** outFrameNumbers) {
    if (outStartFrame != nullptr) *outStartFrame = checkpointFrameCount;
    if (outFrameCount != nullptr) *outFrameCount = 0;
    if (outFrameNumbers != nullptr) *outFrameNumbers = nullptr;
    if (!JsonReader_isObject(framesRoot)) {
        logError("Invalid frames object in %s file '%s'\n", label, path);
        return false;
    }

    int objectLen = JsonReader_objectLength(framesRoot);
    if (checkpointFrameCount == 0) {
        if (objectLen != 0) {
            logError("Invalid nonzero-length segment in %s file '%s' for frame-zero checkpoint\n", label, path);
            return false;
        }
        return true;
    }
    if (objectLen <= 0 || objectLen > checkpointFrameCount) {
        logError("Invalid segment length %d in %s file '%s' for checkpoint frame %d\n",
            objectLen, label, path, (int) checkpointFrameCount);
        return false;
    }

    int32_t* frameNumbers = (int32_t*) safeMalloc((size_t) objectLen * sizeof(int32_t));
    repeat(objectLen, i) {
        const char* key = JsonReader_getJsonKeyByIndex(framesRoot, (int) i);
        if (!parseCanonicalIntegerKey(key, INT32_MAX - 1, &frameNumbers[i])) {
            logError("Invalid non-canonical frame key '%s' in %s file '%s'\n",
                key != nullptr ? key : "(null)", label, path);
            free(frameNumbers);
            return false;
        }
    }
    qsort(frameNumbers, (size_t) objectLen, sizeof(int32_t), compareSegmentFrameNumbers);
    for (int i = 1; i < objectLen; i++) {
        if (frameNumbers[i - 1] == frameNumbers[i]) {
            logError("Duplicate frame key '%d' in %s file '%s'\n", (int) frameNumbers[i], label, path);
            free(frameNumbers);
            return false;
        }
    }

    int32_t terminalFrame = frameNumbers[objectLen - 1];
    if (terminalFrame != checkpointFrameCount - 1) {
        logError("Segment in %s file '%s' ends at frame %d, not checkpoint terminal frame %d\n",
            label, path, (int) terminalFrame, (int) checkpointFrameCount - 1);
        free(frameNumbers);
        return false;
    }
    int32_t startFrame = terminalFrame - objectLen + 1;
    if (startFrame < 0) {
        logError("Segment in %s file '%s' extends before frame zero\n", label, path);
        free(frameNumbers);
        return false;
    }
    repeat(objectLen, i) {
        if (frameNumbers[i] != startFrame + (int32_t) i) {
            logError("Sparse segment frame map in %s file '%s' near frame %d\n",
                label, path, (int) frameNumbers[i]);
            free(frameNumbers);
            return false;
        }
    }

    if (outStartFrame != nullptr) *outStartFrame = startFrame;
    if (outFrameCount != nullptr) *outFrameCount = objectLen;
    if (outFrameNumbers != nullptr) *outFrameNumbers = frameNumbers;
    else free(frameNumbers);
    return true;
}

// Segments are immutable cuts of one monolithic timeline. Connectivity state
// entering the first frame is unknown to the artifact, so a connected first
// frame may inherit metadata from the previous segment. Disconnect/reconnect
// edges inside the segment still obey the exact rising-edge/no-redefinition
// timeline contract.
static bool validateInputSegmentGamepadTimeline(const InputFrame* frames, int32_t frameCount,
    int32_t startFrame, const char* path) {
    repeat(MAX_GAMEPADS, slotIndex) {
        bool wasConnected = false;
        bool hasIdentity = false;
        repeat(frameCount, frameIndex) {
            const InputFrame* frame = &frames[frameIndex];
            if (!frame->hasGamepads) {
                logError("Missing gamepad channel in segment frame %d in input recording file '%s'\n",
                    (int) frameIndex, path);
                return false;
            }
            bool connected = (frame->gamepadConnectedMask & ((uint32_t) 1u << slotIndex)) != 0;
            const InputGamepadMetadata* metadata = findFrameMetadata(frame, (int32_t) slotIndex);
            if (!connected) {
                if (metadata != nullptr) {
                    logError("Metadata for disconnected gamepad slot %d in segment frame %d in input recording file '%s'\n",
                        (int) slotIndex, (int) frameIndex, path);
                    return false;
                }
                hasIdentity = false;
                wasConnected = false;
                continue;
            }

            if (frameIndex == 0) {
                // A nonzero-start segment may inherit identity from its
                // predecessor across the cut. The boot segment (startFrame 0)
                // has no predecessor: a connected first frame there is a true
                // rising edge and must carry connection metadata exactly like
                // the monolithic timeline rule requires.
                if (startFrame == 0 && metadata == nullptr) {
                    logError("Missing boot connection metadata for gamepad slot %d in segment frame 0 in input recording file '%s'\n",
                        (int) slotIndex, path);
                    return false;
                }
                hasIdentity = true;
            } else {
                if (!wasConnected && metadata == nullptr) {
                    logError("Missing connection metadata for gamepad slot %d in segment frame %d in input recording file '%s'\n",
                        (int) slotIndex, (int) frameIndex, path);
                    return false;
                }
                if (wasConnected && metadata != nullptr) {
                    logError("Redefinition of immutable gamepad metadata for slot %d in segment frame %d in input recording file '%s'\n",
                        (int) slotIndex, (int) frameIndex, path);
                    return false;
                }
                if (metadata != nullptr) hasIdentity = true;
                if (!hasIdentity) {
                    logError("Missing inherited gamepad metadata for slot %d in segment frame %d in input recording file '%s'\n",
                        (int) slotIndex, (int) frameIndex, path);
                    return false;
                }
            }
            wasConnected = true;
        }
    }
    return true;
}

typedef struct {
    InputFrame* frames;
    int32_t frameCount;
    int32_t startFrame;
    bool hasMouse;
    bool hasGamepads;
} InputSegmentParseResult;

static void InputSegmentParseResult_destroy(InputSegmentParseResult* result) {
    if (result == nullptr) return;
    if (result->frames != nullptr) {
        repeat(result->frameCount, i) InputFrame_destroy(&result->frames[i]);
        free(result->frames);
    }
    memset(result, 0, sizeof(*result));
}

static bool parseInputRecordingSegmentV2(const char* path, int32_t checkpointFrameCount, InputSegmentParseResult* out) {
    if (out == nullptr) return false;
    memset(out, 0, sizeof(*out));
    char* contents = readWholeRecordingFile(path, "input recording");
    if (contents == nullptr) return false;
    JsonValue* root = JsonReader_parse(contents);
    free(contents);
    if (root == nullptr || !JsonReader_isObject(root)) {
        logError("Invalid JSON in input recording file '%s'\n", path);
        if (root != nullptr) JsonReader_free(root);
        return false;
    }

    bool ok = false;
    int32_t* frameNumbers = nullptr;
    JsonValue* versionValue = JsonReader_getJsonValueByKey(root, "version");
    JsonValue* framesRoot = JsonReader_getJsonValueByKey(root, "frames");
    static const char* const containerKeys[] = {"version", "frames"};
    if (!validateObjectKeys(root, containerKeys, 2, "input recording container") ||
        !JsonReader_isNumber(versionValue) || JsonReader_getDouble(versionValue) != (double) INPUT_RECORDING_FORMAT_V2 ||
        !JsonReader_isObject(framesRoot)) {
        logError("Checkpoint input artifact '%s' is not a dense canonical v2 input segment\n", path);
        goto done;
    }
    if (!collectContiguousSegmentKeys(framesRoot, checkpointFrameCount, path, "input recording",
            &out->startFrame, &out->frameCount, &frameNumbers)) goto done;

    if (out->frameCount > 0) {
        out->frames = (InputFrame*) safeCalloc((size_t) out->frameCount, sizeof(InputFrame));
        repeat(JsonReader_objectLength(framesRoot), i) {
            const char* key = JsonReader_getJsonKeyByIndex(framesRoot, (int) i);
            JsonValue* value = JsonReader_getJsonValueByIndex(framesRoot, (int) i);
            int32_t frameNumber = 0;
            if (!parseCanonicalIntegerKey(key, INT32_MAX - 1, &frameNumber)) goto done;
            int32_t index = frameNumber - out->startFrame;
            if (index < 0 || index >= out->frameCount) goto done;
            InputFrame frame = {0};
            if (!InputFrame_parseJson(value, &frame, true)) {
                logError("Invalid frame object for frame %d in input recording segment '%s'\n", (int) frameNumber, path);
                InputFrame_destroy(&frame);
                goto done;
            }
            out->frames[index] = frame;
            if (frame.hasMouse) out->hasMouse = true;
            if (frame.hasGamepads) out->hasGamepads = true;
        }
        if (!validateInputSegmentGamepadTimeline(out->frames, out->frameCount, out->startFrame, path)) goto done;
    }
    ok = true;

done:
    free(frameNumbers);
    JsonReader_free(root);
    if (!ok) InputSegmentParseResult_destroy(out);
    return ok;
}

typedef struct {
    TimeFrame* frames;
    int32_t frameCount;
    int32_t startFrame;
    TimeFrame initFrame;
    bool hasInitFrame;
    uint32_t initialRandomSeed;
    bool hasInitialRandomSeed;
} TimeSegmentParseResult;

static void TimeSegmentParseResult_destroy(TimeSegmentParseResult* result) {
    if (result == nullptr) return;
    if (result->frames != nullptr) {
        repeat(result->frameCount, i) TimeFrame_destroy(&result->frames[i]);
        free(result->frames);
    }
    if (result->hasInitFrame) TimeFrame_destroy(&result->initFrame);
    memset(result, 0, sizeof(*result));
}

static bool parseTimeRecordingSegmentV2(const char* path, int32_t checkpointFrameCount, TimeSegmentParseResult* out) {
    if (out == nullptr) return false;
    memset(out, 0, sizeof(*out));
    char* contents = readWholeRecordingFile(path, "time recording");
    if (contents == nullptr) return false;
    JsonValue* root = JsonReader_parse(contents);
    free(contents);
    if (root == nullptr || !JsonReader_isObject(root)) {
        logError("Invalid JSON in time recording file '%s'\n", path);
        if (root != nullptr) JsonReader_free(root);
        return false;
    }

    bool ok = false;
    int32_t* frameNumbers = nullptr;
    static const char* const containerKeys[] = {"version", "boot", "init", "frames"};
    if (!timeValidateObjectKeys(root, containerKeys, 4, "time recording container")) goto done;
    JsonValue* versionValue = timeRequiredField(root, "version", "time recording container");
    if (versionValue == nullptr || !JsonReader_isNumber(versionValue) ||
        JsonReader_getDouble(versionValue) != (double) TIME_RECORDING_FORMAT_V2) {
        logError("Checkpoint time artifact '%s' is not a canonical v2 time segment\n", path);
        goto done;
    }

    JsonValue* bootValue = JsonReader_getJsonValueByKey(root, "boot");
    if (bootValue != nullptr) {
        static const char* const bootKeys[] = {"initial_rng_seed"};
        if (!JsonReader_isObject(bootValue) ||
            !timeValidateObjectKeys(bootValue, bootKeys, 1, "time recording boot")) goto done;
        int64_t initialSeed = 0;
        if (!strictTimeIntegerField(bootValue, "initial_rng_seed", "time recording boot", 0, 4294967295LL, &initialSeed)) goto done;
        out->initialRandomSeed = (uint32_t) initialSeed;
        out->hasInitialRandomSeed = true;
    }

    JsonValue* initValue = timeRequiredField(root, "init", "time recording container");
    if (initValue == nullptr || !TimeFrame_parseJson(initValue, &out->initFrame)) {
        logError("Invalid init time object in time recording segment '%s'\n", path);
        goto done;
    }
    out->hasInitFrame = true;

    JsonValue* framesRoot = timeRequiredField(root, "frames", "time recording container");
    if (framesRoot == nullptr || !JsonReader_isObject(framesRoot)) {
        logError("Invalid frames object in time recording segment '%s'\n", path);
        goto done;
    }
    if (!collectContiguousSegmentKeys(framesRoot, checkpointFrameCount, path, "time recording",
            &out->startFrame, &out->frameCount, &frameNumbers)) goto done;

    if (out->frameCount > 0) {
        out->frames = (TimeFrame*) safeCalloc((size_t) out->frameCount, sizeof(TimeFrame));
        repeat(JsonReader_objectLength(framesRoot), i) {
            const char* key = JsonReader_getJsonKeyByIndex(framesRoot, (int) i);
            JsonValue* value = JsonReader_getJsonValueByIndex(framesRoot, (int) i);
            int32_t frameNumber = 0;
            if (!parseCanonicalIntegerKey(key, INT32_MAX - 1, &frameNumber)) goto done;
            int32_t index = frameNumber - out->startFrame;
            if (index < 0 || index >= out->frameCount) goto done;
            TimeFrame frame = {0};
            if (!TimeFrame_parseJson(value, &frame)) {
                logError("Invalid time object for frame %d in time recording segment '%s'\n", (int) frameNumber, path);
                TimeFrame_destroy(&frame);
                goto done;
            }
            out->frames[index] = frame;
        }
    }
    ok = true;

done:
    free(frameNumbers);
    JsonReader_free(root);
    if (!ok) TimeSegmentParseResult_destroy(out);
    return ok;
}

static void InputRecording_clearSegmentAnchor(InputRecording* recording) {
    if (recording == nullptr) return;
    if (recording->hasSegmentAnchorFrame) InputFrame_destroy(&recording->segmentAnchorFrame);
    memset(&recording->segmentAnchorFrame, 0, sizeof(recording->segmentAnchorFrame));
    recording->hasSegmentAnchorFrame = false;
}

static void TimeRecording_clearSegmentAnchor(TimeRecording* recording) {
    if (recording == nullptr) return;
    if (recording->hasSegmentAnchorFrame) TimeFrame_destroy(&recording->segmentAnchorFrame);
    memset(&recording->segmentAnchorFrame, 0, sizeof(recording->segmentAnchorFrame));
    recording->hasSegmentAnchorFrame = false;
}

bool InputRecording_beginNewSegment(InputRecording* recording, int32_t boundaryFrame) {
    if (recording == nullptr || boundaryFrame < 0) return false;
    int32_t frameCount = (int32_t) arrlen(recording->recordedFrames);
    if ((int64_t) recording->recordingSegmentStartFrame + (int64_t) frameCount != (int64_t) boundaryFrame) {
        logError("InputRecording_beginNewSegment: segment covers [%d,%d), not boundary %d\n",
            (int) recording->recordingSegmentStartFrame,
            (int) (recording->recordingSegmentStartFrame + frameCount),
            (int) boundaryFrame);
        return false;
    }

    InputFrame replacementAnchor = {0};
    bool hasReplacementAnchor = false;
    if (frameCount > 0) {
        replacementAnchor = InputFrame_copy(&recording->recordedFrames[frameCount - 1]);
        hasReplacementAnchor = true;
    }

    if (recording->recordedFrames != nullptr) {
        // Destructor-coupled accounting: the decrement happens inside the same
        // loop iteration as each per-frame destroy, so any implementation that
        // fails to execute the destroys - a deleted destroy loop, an
        // arrsetlen(0) shortcut, a bypassed loop body - necessarily leaves the
        // outstanding count positive. arrfree only releases the outer backing
        // store; it is the per-frame destroys that release the heap arrays.
        repeat(frameCount, i) {
            InputRecording_destroyOwnedFrame(recording, &recording->recordedFrames[i]);
        }
        arrfree(recording->recordedFrames);
        recording->recordedFrames = nullptr;
    }
    if (hasReplacementAnchor) {
        InputRecording_clearSegmentAnchor(recording);
        recording->segmentAnchorFrame = replacementAnchor;
        recording->hasSegmentAnchorFrame = true;
    }
    recording->recordingSegmentStartFrame = boundaryFrame;
    return true;
}

bool TimeRecording_beginNewSegment(TimeRecording* recording, int32_t boundaryFrame) {
    if (recording == nullptr || boundaryFrame < 0) return false;
    int32_t frameCount = (int32_t) arrlen(recording->recordedFrames);
    if ((int64_t) recording->recordingSegmentStartFrame + (int64_t) frameCount != (int64_t) boundaryFrame) {
        logError("TimeRecording_beginNewSegment: segment covers [%d,%d), not boundary %d\n",
            (int) recording->recordingSegmentStartFrame,
            (int) (recording->recordingSegmentStartFrame + frameCount),
            (int) boundaryFrame);
        return false;
    }

    TimeFrame replacementAnchor = {0};
    bool hasReplacementAnchor = false;
    if (frameCount > 0) {
        replacementAnchor = TimeFrame_copy(&recording->recordedFrames[frameCount - 1]);
        hasReplacementAnchor = true;
    }

    if (recording->recordedFrames != nullptr) {
        // Destructor-coupled accounting, same contract as the input channel:
        // the decrement is fused with each per-frame destroy execution.
        repeat(frameCount, i) {
            TimeRecording_destroyOwnedFrame(recording, &recording->recordedFrames[i]);
        }
        arrfree(recording->recordedFrames);
        recording->recordedFrames = nullptr;
    }
    if (hasReplacementAnchor) {
        TimeRecording_clearSegmentAnchor(recording);
        recording->segmentAnchorFrame = replacementAnchor;
        recording->hasSegmentAnchorFrame = true;
    }
    recording->recordingSegmentStartFrame = boundaryFrame;
    recording->frameEntropyPendingFinalize = false;
    return true;
}

const TimeFrame* TimeRecording_terminalContinuationFrame(const TimeRecording* recording) {
    if (recording == nullptr) return nullptr;
    if (recording->playbackFrames != nullptr && recording->playbackFrameCount > 0) {
        return &recording->playbackFrames[recording->playbackFrameCount - 1];
    }
    if (recording->hasSegmentAnchorFrame) return &recording->segmentAnchorFrame;
    return nullptr;
}

bool InputRecording_reanchorAtCheckpoint(InputRecording* recording, const char* checkpointInputPath,
    const char* recordFilePath, int32_t restoredFrameCount, bool deterministicContinuation) {
    if (recording == nullptr || checkpointInputPath == nullptr || recordFilePath == nullptr) {
        logError("InputRecording_reanchorAtCheckpoint: null argument\n");
        return false;
    }
    if (restoredFrameCount < 0) {
        logError("InputRecording_reanchorAtCheckpoint: negative frame count %d\n", (int) restoredFrameCount);
        return false;
    }
    if (strcmp(recordFilePath, checkpointInputPath) == 0) {
        logError("InputRecording_reanchorAtCheckpoint: live output path '%s' must differ from the checkpoint artifact path\n", recordFilePath);
        return false;
    }

    InputSegmentParseResult parsed = {0};
    if (!parseInputRecordingSegmentV2(checkpointInputPath, restoredFrameCount, &parsed)) return false;

    InputFrame anchorCopy = {0};
    bool hasAnchorCopy = false;
    if (restoredFrameCount > 0) {
        anchorCopy = InputFrame_copy(&parsed.frames[parsed.frameCount - 1]);
        hasAnchorCopy = true;
    }
    bool playbackHasMouse = parsed.hasMouse;
    bool playbackHasGamepads = parsed.hasGamepads;
    int32_t segmentStartFrame = parsed.startFrame;
    InputSegmentParseResult_destroy(&parsed);
    (void) segmentStartFrame;

    InputRecording_clearSegmentAnchor(recording);
    if (recording->recordedFrames != nullptr) {
        // Destructor-coupled accounting: the decrement is fused with each
        // per-frame destroy execution, so skipping the destroys leaks the
        // count positive regardless of what happens to the outer array.
        repeat(arrlen(recording->recordedFrames), i) {
            InputRecording_destroyOwnedFrame(recording, &recording->recordedFrames[i]);
        }
        arrfree(recording->recordedFrames);
        recording->recordedFrames = nullptr;
    }
    if (recording->playbackFrames != nullptr) {
        repeat(recording->playbackFrameCount, i) InputFrame_destroy(&recording->playbackFrames[i]);
        free(recording->playbackFrames);
        recording->playbackFrames = nullptr;
    }

    recording->recordingSegmentStartFrame = restoredFrameCount;
    if (hasAnchorCopy) {
        recording->segmentAnchorFrame = anchorCopy;
        recording->hasSegmentAnchorFrame = true;
    }
    recording->isRecording = true;
    recording->recordFilePath = recordFilePath;
    recording->lastAppliedPlaybackFrame = -1;
    if (deterministicContinuation) {
        recording->isPlayback = true;
        recording->playbackEnded = true;
        recording->playbackFrames = nullptr;
        recording->playbackFrameCount = restoredFrameCount;
        recording->playbackHasMouse = playbackHasMouse;
        recording->playbackHasGamepads = playbackHasGamepads;
        recording->playbackFormatVersion = INPUT_RECORDING_FORMAT_V2;
    } else {
        recording->isPlayback = false;
        recording->playbackEnded = false;
        recording->playbackFrames = nullptr;
        recording->playbackFrameCount = 0;
        recording->playbackHasMouse = false;
        recording->playbackHasGamepads = false;
        recording->playbackFormatVersion = 0;
    }

    logInfo("InputRecording: Reanchored checkpoint terminal frame from '%s'; live segment resumes at frame %d%s\n",
        checkpointInputPath, (int) restoredFrameCount,
        deterministicContinuation ? " (oracle continuation)" : "");
    return true;
}

bool TimeRecording_reanchorAtCheckpoint(TimeRecording* recording, const char* checkpointTimePath,
    const char* recordFilePath, int32_t restoredFrameCount, bool deterministicContinuation) {
    if (recording == nullptr || checkpointTimePath == nullptr || recordFilePath == nullptr) {
        logError("TimeRecording_reanchorAtCheckpoint: null argument\n");
        return false;
    }
    if (restoredFrameCount < 0) {
        logError("TimeRecording_reanchorAtCheckpoint: negative frame count %d\n", (int) restoredFrameCount);
        return false;
    }
    if (strcmp(recordFilePath, checkpointTimePath) == 0) {
        logError("TimeRecording_reanchorAtCheckpoint: live output path '%s' must differ from the checkpoint artifact path\n", recordFilePath);
        return false;
    }

    TimeSegmentParseResult parsed = {0};
    if (!parseTimeRecordingSegmentV2(checkpointTimePath, restoredFrameCount, &parsed)) return false;

    TimeFrame anchorCopy = {0};
    bool hasAnchorCopy = false;
    if (restoredFrameCount > 0) {
        anchorCopy = TimeFrame_copy(&parsed.frames[parsed.frameCount - 1]);
        hasAnchorCopy = true;
    }
    TimeFrame recordedInitCopy = TimeFrame_copy(&parsed.initFrame);
    TimeFrame playbackInitCopy = {0};
    if (deterministicContinuation) playbackInitCopy = TimeFrame_copy(&parsed.initFrame);
    uint32_t initialRandomSeed = parsed.initialRandomSeed;
    bool hasInitialRandomSeed = parsed.hasInitialRandomSeed;
    TimeSegmentParseResult_destroy(&parsed);

    TimeRecording_clearSegmentAnchor(recording);
    if (recording->hasRecordedInitFrame) TimeFrame_destroy(&recording->recordedInitFrame);
    memset(&recording->recordedInitFrame, 0, sizeof(recording->recordedInitFrame));
    recording->hasRecordedInitFrame = false;
    if (recording->hasPlaybackInitFrame) TimeFrame_destroy(&recording->playbackInitFrame);
    memset(&recording->playbackInitFrame, 0, sizeof(recording->playbackInitFrame));
    recording->hasPlaybackInitFrame = false;
    if (recording->recordedFrames != nullptr) {
        // Destructor-coupled accounting, same contract as the input channel.
        repeat(arrlen(recording->recordedFrames), i) {
            TimeRecording_destroyOwnedFrame(recording, &recording->recordedFrames[i]);
        }
        arrfree(recording->recordedFrames);
        recording->recordedFrames = nullptr;
    }
    if (recording->playbackFrames != nullptr) {
        repeat(recording->playbackFrameCount, i) TimeFrame_destroy(&recording->playbackFrames[i]);
        free(recording->playbackFrames);
        recording->playbackFrames = nullptr;
    }

    recording->recordedInitFrame = recordedInitCopy;
    recording->hasRecordedInitFrame = true;
    recording->initialRandomSeed = initialRandomSeed;
    recording->hasInitialRandomSeed = hasInitialRandomSeed;
    recording->recordingSegmentStartFrame = restoredFrameCount;
    if (hasAnchorCopy) {
        recording->segmentAnchorFrame = anchorCopy;
        recording->hasSegmentAnchorFrame = true;
    }
    recording->frameEntropyPendingFinalize = false;
    recording->isRecording = true;
    recording->recordFilePath = recordFilePath;

    if (deterministicContinuation) {
        recording->isPlayback = true;
        recording->playbackEnded = true;
        recording->deterministicContinuation = true;
        recording->playbackFrames = nullptr;
        recording->playbackFrameCount = restoredFrameCount;
        recording->playbackInitFrame = playbackInitCopy;
        recording->hasPlaybackInitFrame = true;
    } else {
        recording->isPlayback = false;
        recording->playbackEnded = false;
        recording->deterministicContinuation = false;
        recording->playbackFrames = nullptr;
        recording->playbackFrameCount = 0;
        recording->hasPlaybackInitFrame = false;
    }

    logInfo("TimeRecording: Reanchored checkpoint terminal frame from '%s'; live segment resumes at frame %d%s\n",
        checkpointTimePath, (int) restoredFrameCount,
        deterministicContinuation ? " (oracle continuation)" : "");
    return true;
}

bool InputRecording_reloadFromCheckpoint(InputRecording* recording, const char* checkpointInputPath, const char* recordFilePath, int32_t restoredFrameCount, bool deterministicContinuation) {
    if (recording == nullptr || checkpointInputPath == nullptr || recordFilePath == nullptr) {
        logError("InputRecording_reloadFromCheckpoint: null argument\n");
        return false;
    }
    if (restoredFrameCount < 0) {
        logError("InputRecording_reloadFromCheckpoint: negative frame count %d\n", (int) restoredFrameCount);
        return false;
    }
    if (strcmp(recordFilePath, checkpointInputPath) == 0) {
        logError("InputRecording_reloadFromCheckpoint: live output path '%s' must differ from the checkpoint artifact path\n", recordFilePath);
        return false;
    }

    // Parse with the full strict container validation. Nothing about the live
    // object changes unless every check below succeeds.
    InputRecording* parsed = InputRecording_tryCreatePlayer(checkpointInputPath, nullptr);
    if (parsed == nullptr) return false;

    // Checkpoint provenance is always a dense canonical v2 log. Legacy v1
    // artifacts are sparse-tolerant transition-only keyboard logs and cannot
    // seed a faithful branch prefix.
    if (parsed->playbackFormatVersion != INPUT_RECORDING_FORMAT_V2) {
        logError("InputRecording_reloadFromCheckpoint: checkpoint artifact '%s' is not a dense canonical v2 input log\n", checkpointInputPath);
        InputRecording_free(parsed);
        return false;
    }
    if (parsed->playbackFrameCount < restoredFrameCount) {
        logError("InputRecording_reloadFromCheckpoint: checkpoint artifact '%s' holds %d frames, fewer than the requested %d frame prefix\n",
            checkpointInputPath, (int) parsed->playbackFrameCount, (int) restoredFrameCount);
        InputRecording_free(parsed);
        return false;
    }

    // Deep-copy the checkpoint prefix before touching the live object. The
    // recorded channel and the oracle playback channel each own independent
    // arrays, so post-reload mutation of one never leaks into the other.
    InputFrame* recordedCopy = nullptr;
    repeat(restoredFrameCount, frameIndex) {
        InputFrame frameCopy = InputFrame_copy(&parsed->playbackFrames[frameIndex]);
        arrput(recordedCopy, frameCopy);
    }

    InputFrame* playbackCopy = nullptr;
    bool playbackHasMouse = false;
    bool playbackHasGamepads = false;
    if (deterministicContinuation && restoredFrameCount > 0) {
        playbackCopy = (InputFrame*) safeCalloc((size_t) restoredFrameCount, sizeof(InputFrame));
        repeat(restoredFrameCount, frameIndex) {
            playbackCopy[frameIndex] = InputFrame_copy(&parsed->playbackFrames[frameIndex]);
            if (parsed->playbackFrames[frameIndex].hasMouse) playbackHasMouse = true;
            if (parsed->playbackFrames[frameIndex].hasGamepads) playbackHasGamepads = true;
        }
    }

    // Commit: destroy the old live content (any foreign branch lineage dies
    // here) and install the checkpoint lineage in one uninterrupted sequence.
    InputRecording_clearSegmentAnchor(recording);
    if (recording->recordedFrames != nullptr) {
        repeat(arrlen(recording->recordedFrames), i) {
            InputRecording_destroyOwnedFrame(recording, &recording->recordedFrames[i]);
        }
        arrfree(recording->recordedFrames);
    }
    if (recording->playbackFrames != nullptr) {
        repeat(recording->playbackFrameCount, i) {
            InputFrame_destroy(&recording->playbackFrames[i]);
        }
        free(recording->playbackFrames);
    }

    recording->recordedFrames = recordedCopy;
    recording->leakCheckOutstandingFrames += (int64_t) arrlen(recordedCopy);
    recording->recordingSegmentStartFrame = 0;
    recording->isRecording = true;
    recording->recordFilePath = recordFilePath;
    recording->lastAppliedPlaybackFrame = -1;

    if (deterministicContinuation) {
        // Oracle lanes pin the shape of the uninterrupted lane's naturally
        // exhausted recording: playback stays engaged but already ended, so
        // frames at or beyond N never apply and the just-ended transition
        // never refires. InputRecording has no deterministicContinuation
        // channel; isPlayback=true + playbackEnded=true is the pinned state.
        recording->isPlayback = true;
        recording->playbackEnded = true;
        recording->playbackFrames = playbackCopy;
        recording->playbackFrameCount = restoredFrameCount;
        recording->playbackHasMouse = playbackHasMouse;
        recording->playbackHasGamepads = playbackHasGamepads;
        recording->playbackFormatVersion = INPUT_RECORDING_FORMAT_V2;
    } else {
        recording->isPlayback = false;
        recording->playbackEnded = false;
        recording->playbackFrames = nullptr;
        recording->playbackFrameCount = 0;
        recording->playbackHasMouse = false;
        recording->playbackHasGamepads = false;
        recording->playbackFormatVersion = 0;
    }

    InputRecording_free(parsed);
    logInfo("InputRecording: Reloaded %d checkpoint frames from '%s' into live-record mode%s\n",
        (int) restoredFrameCount, checkpointInputPath, deterministicContinuation ? " (oracle continuation)" : "");
    return true;
}

bool TimeRecording_reloadFromCheckpoint(TimeRecording* recording, const char* checkpointTimePath, const char* recordFilePath, int32_t restoredFrameCount, bool deterministicContinuation) {
    if (recording == nullptr || checkpointTimePath == nullptr || recordFilePath == nullptr) {
        logError("TimeRecording_reloadFromCheckpoint: null argument\n");
        return false;
    }
    if (restoredFrameCount < 0) {
        logError("TimeRecording_reloadFromCheckpoint: negative frame count %d\n", (int) restoredFrameCount);
        return false;
    }
    if (strcmp(recordFilePath, checkpointTimePath) == 0) {
        logError("TimeRecording_reloadFromCheckpoint: live output path '%s' must differ from the checkpoint artifact path\n", recordFilePath);
        return false;
    }

    // Parse with the full strict container validation. Nothing about the live
    // object changes unless every check below succeeds.
    TimeRecording* parsed = TimeRecording_tryCreatePlayer(checkpointTimePath, nullptr);
    if (parsed == nullptr) return false;

    if (parsed->playbackFrameCount < restoredFrameCount) {
        logError("TimeRecording_reloadFromCheckpoint: checkpoint artifact '%s' holds %d frames, fewer than the requested %d frame prefix\n",
            checkpointTimePath, (int) parsed->playbackFrameCount, (int) restoredFrameCount);
        TimeRecording_free(parsed);
        return false;
    }

    // Deep-copy the checkpoint prefix, the init frame, and boot provenance
    // before touching the live object.
    TimeFrame* recordedCopy = nullptr;
    repeat(restoredFrameCount, frameIndex) {
        TimeFrame frameCopy = TimeFrame_copy(&parsed->playbackFrames[frameIndex]);
        arrput(recordedCopy, frameCopy);
    }
    TimeFrame recordedInitCopy = TimeFrame_copy(&parsed->playbackInitFrame);

    TimeFrame* playbackCopy = nullptr;
    TimeFrame playbackInitCopy = {0};
    if (deterministicContinuation) {
        if (restoredFrameCount > 0) {
            playbackCopy = (TimeFrame*) safeCalloc((size_t) restoredFrameCount, sizeof(TimeFrame));
            repeat(restoredFrameCount, frameIndex) {
                playbackCopy[frameIndex] = TimeFrame_copy(&parsed->playbackFrames[frameIndex]);
            }
        }
        playbackInitCopy = TimeFrame_copy(&parsed->playbackInitFrame);
    }
    uint32_t initialRandomSeed = parsed->initialRandomSeed;
    bool hasInitialRandomSeed = parsed->hasInitialRandomSeed;

    // Commit: destroy the old live content and install the checkpoint
    // lineage in one uninterrupted sequence.
    TimeRecording_clearSegmentAnchor(recording);
    if (recording->hasRecordedInitFrame) TimeFrame_destroy(&recording->recordedInitFrame);
    memset(&recording->recordedInitFrame, 0, sizeof(TimeFrame));
    recording->hasRecordedInitFrame = false;
    if (recording->hasPlaybackInitFrame) TimeFrame_destroy(&recording->playbackInitFrame);
    memset(&recording->playbackInitFrame, 0, sizeof(TimeFrame));
    recording->hasPlaybackInitFrame = false;
    if (recording->recordedFrames != nullptr) {
        repeat(arrlen(recording->recordedFrames), i) {
            TimeRecording_destroyOwnedFrame(recording, &recording->recordedFrames[i]);
        }
        arrfree(recording->recordedFrames);
    }
    if (recording->playbackFrames != nullptr) {
        repeat(recording->playbackFrameCount, i) {
            TimeFrame_destroy(&recording->playbackFrames[i]);
        }
        free(recording->playbackFrames);
    }

    recording->recordedFrames = recordedCopy;
    recording->leakCheckOutstandingFrames += (int64_t) arrlen(recordedCopy);
    recording->recordingSegmentStartFrame = 0;
    recording->recordedInitFrame = recordedInitCopy;
    recording->hasRecordedInitFrame = true;
    recording->initialRandomSeed = initialRandomSeed;
    recording->hasInitialRandomSeed = hasInitialRandomSeed;
    recording->frameEntropyPendingFinalize = false;
    recording->isRecording = true;
    recording->recordFilePath = recordFilePath;

    if (deterministicContinuation) {
        // Time playback must stay engaged: applyPlaybackFrame early-returns on
        // !isPlayback before the deterministic-continuation branch, so oracle
        // lanes pin isPlayback=true + playbackEnded=true with continuation
        // armed. The dense playback array ends exactly at terminal frame N-1,
        // the base the continuation synthesizes every post-restore frame from.
        recording->isPlayback = true;
        recording->playbackEnded = true;
        recording->deterministicContinuation = true;
        recording->playbackFrames = playbackCopy;
        recording->playbackFrameCount = restoredFrameCount;
        recording->playbackInitFrame = playbackInitCopy;
        recording->hasPlaybackInitFrame = true;
    } else {
        recording->isPlayback = false;
        recording->playbackEnded = false;
        recording->deterministicContinuation = false;
        recording->playbackFrames = nullptr;
        recording->playbackFrameCount = 0;
        recording->hasPlaybackInitFrame = false;
    }

    TimeRecording_free(parsed);
    logInfo("TimeRecording: Reloaded init + %d checkpoint frames from '%s' into live-record mode%s\n",
        (int) restoredFrameCount, checkpointTimePath, deterministicContinuation ? " (oracle continuation)" : "");
    return true;
}

bool TimeRecording_isPlaybackActive(TimeRecording* recording) {
    return recording != nullptr && recording->isPlayback && !recording->playbackEnded;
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
