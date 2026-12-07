#include "snapshot/capture_input.h"

#include "runner.h"
#include "snapshot/capture_common.h"

#include <stdlib.h>
#include <string.h>

static size_t capture_input_bounded_strlen(const char* bytes, size_t cap) {
    size_t len = 0;
    while (len < cap && bytes[len] != '\0') len++;
    return len;
}

static char* capture_input_copy_bounded(const char* bytes, size_t cap, uint32_t* outLen) {
    size_t len = capture_input_bounded_strlen(bytes, cap);
    char* copy = (char*)malloc(len + 1u);
    if (copy == nullptr) return nullptr;
    memcpy(copy, bytes, len);
    copy[len] = '\0';
    *outLen = (uint32_t)len;
    return copy;
}

static void capture_input_free(VssnapInpt* input) {
    free(input->keyboard.string);
    for (size_t i = 0; i < VSSNAP_INPT_GAMEPAD_COUNT; i++) {
        free(input->gamepads[i].description);
        free(input->gamepads[i].guid);
    }
}

static bool capture_input_fill_keyboard(const RunnerKeyboardState* src, VssnapInptKeyboard* out,
                                        CaptureInstancesError* error) {
    for (size_t i = 0; i < GML_KEY_COUNT; i++) {
        out->keyDown[i] = src->keyDown[i] ? 1 : 0;
        out->keyPressed[i] = src->keyPressed[i] ? 1 : 0;
        out->keyReleased[i] = src->keyReleased[i] ? 1 : 0;
        out->keyMap[i] = src->keyMap[i];
    }
    out->lastKey = src->lastKey;
    out->lastNonSaveStateKey = src->lastNonSaveStateKey;
    out->lastChar[0] = (uint8_t)src->lastChar[0];
    out->lastChar[1] = (uint8_t)src->lastChar[1];
    if (src->stringLen < 0 || src->stringLen >= (int32_t)VSSNAP_INPT_KEYBOARD_STRING_CAP) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "keyboard_string length %d outside wire cap", src->stringLen);
    }
    out->stringLength = (uint32_t)src->stringLen;
    out->string = (char*)malloc((size_t)out->stringLength + 1u);
    if (out->string == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "keyboard string allocation failed");
    }
    memcpy(out->string, src->string, out->stringLength);
    out->string[out->stringLength] = '\0';
    return true;
}

static void capture_input_fill_mouse(const RunnerMouseState* src, VssnapInptMouse* out) {
    out->screenX = src->screenX;
    out->screenY = src->screenY;
    out->normalizedX = src->normalizedX;
    out->normalizedY = src->normalizedY;
    out->roomX = src->roomX;
    out->roomY = src->roomY;
    for (size_t i = 0; i < GML_MOUSE_BUTTON_COUNT; i++) {
        out->buttonDown[i] = src->buttonDown[i] ? 1 : 0;
        out->buttonPressed[i] = src->buttonPressed[i] ? 1 : 0;
        out->buttonReleased[i] = src->buttonReleased[i] ? 1 : 0;
    }
    out->wheelUp = src->wheelUp ? 1 : 0;
    out->wheelDown = src->wheelDown ? 1 : 0;
    out->currentButton = src->currentButton;
    out->lastButton = src->lastButton;
}

static bool capture_input_fill_gamepads(const RunnerGamepadState* src, VssnapInpt* out,
                                        CaptureInstancesError* error) {
    out->connectedCount = src->connectedCount;
    for (size_t slot = 0; slot < MAX_GAMEPADS; slot++) {
        const GamepadSlot* in = &src->slots[slot];
        VssnapInptGamepad* pad = &out->gamepads[slot];
        pad->connectedPrev = in->connectedPrev ? 1 : 0;
        pad->connected = in->connected ? 1 : 0;
        pad->jid = in->jid;
        pad->description = capture_input_copy_bounded(in->description, sizeof(in->description), &pad->descriptionLength);
        pad->guid = capture_input_copy_bounded(in->guid, sizeof(in->guid), &pad->guidLength);
        if (pad->description == nullptr || pad->guid == nullptr) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                "gamepad string allocation failed");
        }
        for (size_t i = 0; i < GP_BUTTON_COUNT; i++) {
            pad->buttonDownPrev[i] = in->buttonDownPrev[i] ? 1 : 0;
            pad->buttonDown[i] = in->buttonDown[i] ? 1 : 0;
            pad->buttonPressed[i] = in->buttonPressed[i] ? 1 : 0;
            pad->buttonReleased[i] = in->buttonReleased[i] ? 1 : 0;
            pad->buttonValue[i] = in->buttonValue[i];
        }
        for (size_t i = 0; i < GP_AXIS_COUNT; i++) pad->axisValue[i] = in->axisValue[i];
        pad->deadzone = in->deadzone;
        pad->triggerThreshold = in->triggerThreshold;
    }
    return true;
}

bool capture_input(struct Runner* runner, uint8_t** outInputBytes, size_t* outInputLen,
                   CaptureInstancesError* error) {
    if (outInputBytes == nullptr || outInputLen == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "INPT output arguments are null");
    }
    *outInputBytes = nullptr;
    *outInputLen = 0;
    if (runner == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "INPT runner is null");
    }
    if (runner->keyboard == nullptr || runner->mouse == nullptr || runner->gamepads == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "runner keyboard/mouse/gamepads state is null");
    }

    VssnapInpt input;
    memset(&input, 0, sizeof(input));
    bool ok = capture_input_fill_keyboard(runner->keyboard, &input.keyboard, error);
    if (ok) capture_input_fill_mouse(runner->mouse, &input.mouse);
    ok = ok && capture_input_fill_gamepads(runner->gamepads, &input, error);
    if (ok) {
        const char* invalid = vssnap_inpt_validate_wire_shape(&input);
        if (invalid != nullptr) {
            ok = capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "INPT wire validation failed: %s", invalid);
        }
    }
    if (ok) {
        VssnapWireWriter writer;
        vssnap_wire_writer_init(&writer);
        if (!vssnap_inpt_encode_wire(&input, &writer)) {
            vssnap_wire_writer_free(&writer);
            ok = capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE, "INPT wire encode failed");
        } else {
            ok = capture_common_finish_writer(&writer, outInputBytes, outInputLen, error, "INPT");
        }
    }
    capture_input_free(&input);
    return ok;
}
